// ConnectionManager: session lifecycle, handshake cookies, authentication, packet tags and replay
// protection, rate limiting. A TestClient speaks DWEP v3 directly to the manager (no network).
#include "dwe/network/ConnectionManager.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <tuple>

using namespace std::chrono;
using namespace dwe::core;
using namespace dwe::network;

namespace {
int failures = 0;
void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

const auto start = TimePoint{} + seconds(100);

ConnectionConfig test_config() {
    ConnectionConfig c;
    c.security.random = deterministic_random(1234);  // reproducible secret and session keys
    return c;
}

std::size_t wire_size(const Packet& p) {
    std::vector<std::uint8_t> bytes;
    return serialize(p, bytes) ? bytes.size() : 0;
}

struct TestClient {
    NetworkEndpoint ep;
    std::uint64_t nonce;
    std::vector<std::uint8_t> credentials;
    std::vector<std::uint8_t> cookie;
    SessionId id{0};
    PlayerId player{0};
    SessionKeys keys;
    bool has_keys{false};
    std::uint64_t pn{1};
    ReplayWindow replay;
    std::uint32_t seq{1};
    std::optional<RejectReason> rejected;

    TestClient(NetworkEndpoint endpoint, std::uint64_t n, std::vector<std::uint8_t> creds = {})
        : ep(std::move(endpoint)), nonce(n), credentials(std::move(creds)) {}

    Packet hello_packet(bool with_cookie) {
        HelloMessage h;
        h.nonce = nonce;
        if (with_cookie) { h.cookie = cookie; h.credentials = credentials; }
        Packet p;
        p.type = MessageType::Hello;
        p.sequence = seq++;
        encode_hello_payload(h, p.payload);
        return p;
    }
    ConnectionResult hello(ConnectionManager& m, TimePoint now, bool with_cookie) {
        return m.process(hello_packet(with_cookie), ep, now);
    }
    bool accept_challenge(const ConnectionResult& r) {
        ChallengeMessage c;
        if (!r.response || r.response->type != MessageType::Challenge || !decode_challenge_payload(r.response->payload, c) || c.nonce != nonce) return false;
        cookie.assign(c.cookie.begin(), c.cookie.end());
        return true;
    }
    bool accept_welcome(const ConnectionResult& r) {
        WelcomeMessage w;
        if (!r.response || r.response->type != MessageType::Welcome || !decode_welcome_payload(r.response->payload, w) || w.nonce != nonce) return false;
        id = w.session_id;
        player = w.player_id;
        keys = derive_session_keys(w.session_key, true);
        has_keys = true;
        pn = 1;
        replay = ReplayWindow{};
        return true;
    }
    void note_reject(const ConnectionResult& r) {
        RejectMessage rj;
        if (r.response && r.response->type == MessageType::Reject && decode_reject_payload(r.response->payload, rj) && rj.nonce == nonce) rejected = rj.reason;
    }
    // Full handshake: Hello -> Challenge -> Hello(cookie, credentials) -> Welcome | Reject. Returns the last result.
    ConnectionResult handshake(ConnectionManager& m, TimePoint now) {
        auto first = hello(m, now, false);
        if (!accept_challenge(first)) return first;
        auto second = hello(m, now, true);
        if (!accept_welcome(second)) note_reject(second);
        return second;
    }

    Packet seal(Packet inner) { seal_packet(inner, keys.send, pn++); return inner; }
    Packet channel(ChannelId ch, std::uint32_t sequence, std::vector<std::uint8_t> data) {
        Packet p;
        p.type = MessageType::ChannelData;
        p.sequence = sequence;
        encode_channel_payload(ChannelMessage{id, ch, std::move(data)}, p.payload);
        return seal(p);
    }
    Packet disconnect() {
        Packet p;
        p.type = MessageType::Disconnect;
        p.sequence = seq++;
        encode_disconnect_payload(DisconnectMessage{id, DisconnectReason::Requested}, p.payload);
        return seal(p);
    }
    Packet ping(std::uint32_t sequence) {
        Packet p;
        p.type = MessageType::Ping;
        p.sequence = sequence;
        encode_session_id(id, p.payload);
        return seal(p);
    }
    Packet ack(ChannelId ch, std::uint32_t next_expected, std::uint64_t bits) {
        Packet p;
        p.type = MessageType::Ack;
        p.sequence = seq++;
        encode_ack_payload(AckMessage{id, {{ch, next_expected, bits}}}, p.payload);
        return seal(p);
    }
    // Verifies a packet that came from the server (tag + replay) and returns its inner form.
    bool open(Packet p, Packet& inner) {
        std::uint64_t n = 0;
        if (!open_packet(p, keys.receive, n)) return false;
        if (replay.check_and_mark(n) != ReplayWindow::Result::Accepted) return false;
        inner = std::move(p);
        return true;
    }
};

std::size_t count_type(const std::vector<OutgoingPacket>& v, MessageType t) {
    std::size_t n = 0;
    for (const auto& o : v) n += o.packet.type == t;
    return n;
}

struct Rng {
    std::uint64_t s;
    explicit Rng(std::uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ULL + 12345) {}
    std::uint64_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
};

// Login service double: answers after a delay (asynchronous), credentials = {player_id, ok_flag}.
class DelayedAuthenticator final : public IAuthenticator {
public:
    explicit DelayedAuthenticator(Duration delay) : delay_(delay) {}
    AuthResult begin(AuthTicket ticket, const AuthRequest& request, TimePoint now) override {
        ++begins;
        Entry e;
        e.ready_at = now + delay_;
        e.player = request.credentials.empty() ? 0 : request.credentials[0];
        e.ok = request.credentials.size() < 2 || request.credentials[1] != 0;
        entries_[ticket] = e;
        return {AuthStatus::Pending, {}};
    }
    std::optional<AuthResult> poll(AuthTicket ticket, TimePoint now) override {
        const auto it = entries_.find(ticket);
        if (it == entries_.end() || now < it->second.ready_at) return std::nullopt;
        AuthResult r;
        r.status = it->second.ok ? AuthStatus::Accepted : AuthStatus::Rejected;
        r.identity.player_id = it->second.player;
        entries_.erase(it);
        return r;
    }
    void cancel(AuthTicket ticket) override { ++cancels; entries_.erase(ticket); }
    int begins = 0, cancels = 0;
private:
    struct Entry { TimePoint ready_at; PlayerId player; bool ok; };
    Duration delay_;
    std::unordered_map<AuthTicket, Entry> entries_;
};

// ------------------------------------------------------------------------------------------------
void test_handshake_and_session_lifecycle() {
    ConnectionManager manager(test_config());
    TestClient a({"127.0.0.1", 40001}, 0xAAAA);

    auto first = a.hello(manager, start, false);
    check(first.challenged && first.response && first.response->type == MessageType::Challenge, "the first Hello is answered with a Challenge");
    check(manager.active_sessions() == 0 && manager.pending_logins() == 0, "no state exists after the first Hello");
    check(!first.session_created && !first.accepted, "the first Hello creates nothing");
    check(wire_size(*first.response) < wire_size(a.hello_packet(false)), "the Challenge is smaller than the Hello (no amplification)");
    check(first.response->sequence == 1, "the Challenge echoes the Hello's envelope sequence");

    check(a.accept_challenge(first), "the Challenge echoes our nonce and carries a cookie");
    auto second = a.hello(manager, start, true);
    check(second.accepted && second.session_created && a.accept_welcome(second), "a Hello with a valid cookie creates the session");
    check(second.session_id == a.id && a.id != 0 && manager.has_session(a.id) && manager.active_sessions() == 1, "session registered");
    check(a.player == 0, "an anonymous login gets player ID 0");
    check(wire_size(*second.response) <= wire_size(a.hello_packet(true)), "the Welcome is not larger than the Hello");
    check(manager.take_connected().size() == 1, "a connected-session event was queued");

    // Retransmitted Hello (our Welcome was lost): same session, same key.
    TestClient again = a;
    auto retransmit = again.hello(manager, start + seconds(1), true);
    SessionId id_before = a.id;
    check(retransmit.accepted && !retransmit.session_created && again.accept_welcome(retransmit) && again.id == id_before, "a retransmitted Hello is answered idempotently with the same session");
    check(manager.take_connected().empty() && manager.active_sessions() == 1, "no second session was created");

    // Application data: sealed ChannelData is accepted.
    auto data = manager.process(a.channel(ChannelId::Input, 1, {1, 2, 3, 4}), a.ep, start + seconds(2));
    check(data.accepted && data.delivered.size() == 1 && data.delivered[0].data == std::vector<std::uint8_t>({1, 2, 3, 4}), "sealed channel data is delivered");
    check(!data.response, "the manager does not echo; the application decides what to answer");

    // Ping -> sealed Echo.
    auto echo = manager.process(a.ping(77), a.ep, start + seconds(2));
    Packet inner;
    check(echo.response && echo.response->type == MessageType::Echo && a.open(*echo.response, inner) && inner.sequence == 77, "Ping is answered with a sealed Echo");

    // Disconnect: confirmed with a sealed DisconnectAck, session removed.
    auto bye = manager.process(a.disconnect(), a.ep, start + seconds(3));
    check(bye.accepted && bye.disconnected && bye.response && bye.response->type == MessageType::DisconnectAck && a.open(*bye.response, inner), "Disconnect closes the session and is confirmed (sealed)");
    check(!manager.has_session(a.id), "session removed");
    auto after = manager.process(a.channel(ChannelId::Input, 2, {1}), a.ep, start + seconds(4));
    check(!after.accepted && !after.response, "packets for a closed session are dropped silently");

    // Expiry.
    TestClient b({"127.0.0.1", 40002}, 0xBBBB);
    b.handshake(manager, start + seconds(10));
    ConnectionManager small(ConnectionConfig{});
    check(manager.expire(start + seconds(10) + seconds(15)) == 1 && manager.active_sessions() == 0, "idle session expired by sweep");
    check(count_type(manager.take_outgoing(), MessageType::Disconnect) == 1, "the expired peer is told (sealed Disconnect, best effort)");
}

void test_capacity_and_restart() {
    ConnectionConfig cfg = test_config();
    cfg.max_sessions = 2;
    ConnectionManager manager(cfg);
    TestClient a({"10.0.0.1", 1000}, 1), b({"10.0.0.2", 1000}, 2), c({"10.0.0.3", 1000}, 3);
    a.handshake(manager, start);
    b.handshake(manager, start);
    auto full = c.handshake(manager, start);
    c.note_reject(full);
    check(!full.accepted && c.rejected == RejectReason::ServerFull, "capacity limit: the third client gets Reject(ServerFull) with its nonce echoed");
    check(wire_size(*full.response) <= wire_size(c.hello_packet(true)), "the Reject is not larger than the Hello");

    // A restarted client (same endpoint, new nonce) replaces its old session and gets fresh sequence state.
    ConnectionManager m2(test_config());
    TestClient first({"10.0.0.7", 5000}, 111);
    first.handshake(m2, start);
    for (std::uint32_t s = 1; s <= 3; ++s)
        check(m2.process(first.channel(ChannelId::Control, s, {static_cast<std::uint8_t>(s)}), first.ep, start).delivered.size() == 1, "first incarnation message");
    TestClient second({"10.0.0.7", 5000}, 222);
    second.handshake(m2, start + seconds(1));
    check(second.id != first.id && m2.has_session(second.id) && !m2.has_session(first.id) && m2.stats().sessions_replaced == 1, "a different nonce from the same endpoint replaces the session");
    check(m2.process(second.channel(ChannelId::Control, 1, {42}), second.ep, start + seconds(1)).delivered.size() == 1, "sequence 1 of the new incarnation is delivered (no stale state)");
    check(!m2.process(first.channel(ChannelId::Control, 4, {1}), first.ep, start + seconds(1)).accepted, "the old session is dead (and its keys too)");
}

void test_cookies() {
    ConnectionManager manager(test_config());
    TestClient a({"10.1.1.1", 4000}, 0x1111);
    auto challenge = a.hello(manager, start, false);
    a.accept_challenge(challenge);
    const auto good = a.cookie;

    auto try_cookie = [&](std::vector<std::uint8_t> cookie, const NetworkEndpoint& from, std::uint64_t nonce, TimePoint now) {
        TestClient t(from, nonce);
        t.cookie = std::move(cookie);
        return t.hello(manager, now, true);
    };
    auto wrong = good; wrong[0] ^= 1;
    auto r = try_cookie(wrong, a.ep, a.nonce, start);
    check(r.challenged && !r.session_created, "a cookie with one flipped bit is not accepted (a new Challenge is sent instead)");
    check(try_cookie(good, NetworkEndpoint{"10.1.1.2", 4000}, a.nonce, start).challenged, "a cookie is bound to the address it was issued for (other IP)");
    check(try_cookie(good, NetworkEndpoint{"10.1.1.1", 4001}, a.nonce, start).challenged, "...and to the port");
    check(try_cookie(good, a.ep, a.nonce + 1, start).challenged, "...and to the client nonce");
    check(manager.active_sessions() == 0, "none of the invalid cookies created a session");
    check(manager.stats().cookie_failures == 4, "cookie failures are counted");

    // Epoch rotation: valid in the interval it was issued in and the next one, not after that.
    auto in_next = try_cookie(good, a.ep, a.nonce, start + seconds(10));
    check(in_next.session_created, "a cookie is still valid one interval later");
    ConnectionManager m2(test_config());
    TestClient b({"10.1.1.1", 4000}, 0x1111);
    b.accept_challenge(b.hello(m2, start, false));
    check(b.hello(m2, start + seconds(25), true).challenged, "a cookie older than two intervals is refused");
    // A server restart (new secret) invalidates all outstanding cookies.
    ConnectionConfig other = test_config();
    other.security.random = deterministic_random(999);
    ConnectionManager restarted(other);
    TestClient c({"10.1.1.1", 4000}, 0x1111);
    c.accept_challenge(c.hello(manager, start, false));
    check(c.hello(restarted, start, true).challenged, "cookies do not survive a server restart (new secret)");
    // Only the server holding the secret can mint a valid cookie.
    check(c.hello(manager, start, true).accepted, "...while the issuing server accepts it (here: idempotently, the session of the same endpoint and nonce exists)");
}

void test_anti_amplification_and_spoofed_flood() {
    // Property: no reply to an unauthenticated sender is ever larger than what it sent.
    ConnectionManager manager(test_config());
    Rng rng(5);
    std::size_t replies = 0, requests = 0;
    for (int i = 0; i < 20000; ++i) {
        Packet p;
        p.type = static_cast<MessageType>(1 + rng.next() % 11);
        p.sequence = static_cast<std::uint32_t>(rng.next());
        const std::size_t len = static_cast<std::size_t>(rng.next() % 200);
        for (std::size_t k = 0; k < len; ++k) p.payload.push_back(static_cast<std::uint8_t>(rng.next()));
        if (p.type == MessageType::Hello && rng.next() % 2) {  // structurally valid Hello
            HelloMessage h;
            h.nonce = rng.next() | 1;
            if (rng.next() % 2) { h.cookie.assign(kCookieSize, static_cast<std::uint8_t>(rng.next())); }
            h.credentials.assign(static_cast<std::size_t>(rng.next() % 40), 7);
            p.payload.clear();
            encode_hello_payload(h, p.payload);
        }
        const NetworkEndpoint from{"10.9." + std::to_string(rng.next() % 200) + "." + std::to_string(rng.next() % 250), static_cast<std::uint16_t>(1 + rng.next() % 60000)};
        const auto r = manager.process(p, from, start + microseconds(i * 100));
        ++requests;
        if (r.response) {
            ++replies;
            check(wire_size(*r.response) <= wire_size(p), "reply to an unauthenticated packet is never larger than the packet");
        }
    }
    check(replies > 0 && requests > replies, "the property was exercised on both answered and ignored packets");
    check(manager.active_sessions() == 0 && manager.pending_logins() == 0, "20000 random packets from random addresses created no state");

    // Spoofed-source Hello flood: every forged address gets at most one small Challenge and costs no memory.
    ConnectionConfig cfg = test_config();
    cfg.rate = RateLimitConfig::unlimited();  // measure the cookie mechanism itself, not the limiter
    ConnectionManager flooded(cfg);
    std::size_t challenges = 0;
    for (int i = 0; i < 100000; ++i) {
        TestClient spoof({"172.16." + std::to_string(i / 250 % 250) + "." + std::to_string(i % 250 + 1), static_cast<std::uint16_t>(1024 + i % 60000)}, static_cast<std::uint64_t>(i) + 1);
        const auto r = spoof.hello(flooded, start, false);
        challenges += r.challenged;
        if (r.session_created || r.accepted) check(false, "a spoofed Hello must never create a session");
    }
    check(challenges == 100000 && flooded.active_sessions() == 0 && flooded.pending_logins() == 0, "100000 spoofed Hellos: 100000 Challenges, zero sessions, zero pending logins");
    check(flooded.stats().sessions_created == 0, "no session was ever created by the flood");

    // The CPU guard on cookie generation bounds the work an attacker can force.
    ConnectionConfig guarded = test_config();
    guarded.rate = RateLimitConfig::unlimited();
    guarded.rate.challenge_global = {10.0, 20.0, true};
    ConnectionManager g(guarded);
    std::size_t answered = 0;
    for (int i = 0; i < 1000; ++i) {
        TestClient spoof({"172.17.0." + std::to_string(i % 250 + 1), static_cast<std::uint16_t>(2000 + i)}, static_cast<std::uint64_t>(i) + 1);
        answered += spoof.hello(g, start, false).challenged;
    }
    check(answered == 20 && g.stats().challenge_rate_limited == 980, "the global challenge limit caps cookie computations (20 of 1000 answered)");
}

void test_packet_authentication_and_replay() {
    ConnectionConfig no_limits = test_config();
    no_limits.rate = RateLimitConfig::unlimited();  // this test is about tags and replays; it sends 1100 packets at once
    ConnectionManager manager(no_limits);
    TestClient c({"10.2.2.2", 5000}, 0x2222);
    c.handshake(manager, start);
    const auto sid = c.id;

    // Legitimate traffic.
    check(manager.process(c.channel(ChannelId::Input, 1, {1}), c.ep, start).accepted, "authentic packet accepted");

    // A packet without a trailer, with a bad tag, from a wrong key, and with a flipped bit are all dropped.
    Packet raw;
    raw.type = MessageType::ChannelData;
    raw.sequence = 2;
    encode_channel_payload(ChannelMessage{sid, ChannelId::Input, {9}}, raw.payload);
    auto unsealed = manager.process(raw, c.ep, start);
    check(!unsealed.accepted && !unsealed.response && unsealed.delivered.empty(), "an unauthenticated session packet is dropped, with no reply");
    TestClient forger({"10.2.2.2", 5000}, 0x9999);
    forger.id = sid;
    forger.keys = derive_session_keys(std::vector<std::uint8_t>(32, 0x42), true);
    forger.has_keys = true;
    check(!manager.process(forger.channel(ChannelId::Input, 2, {9}), c.ep, start).accepted, "a packet sealed with the wrong key is dropped (forging needs the session key)");
    auto genuine = c.channel(ChannelId::Input, 3, {5, 5, 5});
    auto flipped = genuine;
    flipped.payload[12] ^= 0x01;
    check(!manager.process(flipped, c.ep, start).accepted, "a flipped bit is detected");
    check(manager.stats().tag_failures >= 2, "tag failures are counted");
    check(manager.process(genuine, c.ep, start).accepted, "...while the genuine packet is still accepted afterwards (forgeries did not poison the window)");

    // Replay protection.
    const auto replays_before = manager.stats().replays_dropped;
    auto replayed = manager.process(genuine, c.ep, start + seconds(1));
    check(!replayed.accepted && replayed.delivered.empty() && !replayed.response, "a captured packet re-sent verbatim is dropped as a replay");
    check(manager.stats().replays_dropped == replays_before + 1, "replays are counted");
    auto p10 = c.channel(ChannelId::Input, 10, {10});
    auto p11 = c.channel(ChannelId::Input, 11, {11});
    check(manager.process(p11, c.ep, start).accepted && manager.process(p10, c.ep, start).accepted, "reordering inside the window is tolerated");
    check(!manager.process(p10, c.ep, start).accepted && !manager.process(p11, c.ep, start).accepted, "...but each packet only once");
    // Far beyond the window: too old.
    auto ancient = c.channel(ChannelId::Input, 12, {12});  // sealed now, delivered after the window moved on
    for (int i = 0; i < 1100; ++i) manager.process(c.channel(ChannelId::Input, static_cast<std::uint32_t>(100 + i), {1}), c.ep, start);
    check(!manager.process(ancient, c.ep, start).accepted, "a packet older than the replay window is dropped");

    // A replayed Disconnect must not kill a later session, and a forged one must not kill this one.
    Packet bye = c.disconnect();
    check(!manager.process(forger.disconnect(), c.ep, start).disconnected && manager.has_session(sid), "a forged Disconnect (right session ID and address, wrong key) is ignored");
    auto stranger_endpoint = manager.process(bye, NetworkEndpoint{"6.6.6.6", 1}, start);
    check(!stranger_endpoint.accepted && manager.has_session(sid), "a genuine packet replayed from another address is ignored");
    check(manager.process(bye, c.ep, start).disconnected, "the genuine Disconnect works");

    // Forged / replayed packets must not keep a session alive.
    ConnectionManager m2(test_config());
    TestClient d({"10.3.3.3", 6000}, 0x3333);
    d.handshake(m2, start);
    auto good = d.channel(ChannelId::Input, 1, {1});
    check(m2.process(good, d.ep, start).accepted, "genuine packet at t=0");
    for (int s = 1; s <= 14; ++s) {  // an attacker keeps hammering: replays and forgeries every second
        m2.process(good, d.ep, start + seconds(s));
        TestClient fk({"10.3.3.3", 6000}, 1);
        fk.id = d.id; fk.keys = derive_session_keys(std::vector<std::uint8_t>(32, 1), true); fk.has_keys = true;
        m2.process(fk.channel(ChannelId::Input, 2, {1}), d.ep, start + seconds(s));
    }
    check(!m2.process(d.channel(ChannelId::Input, 3, {1}), d.ep, start + seconds(15)).accepted, "replays and forgeries do not refresh liveness: the idle session expired on time");

    {   // A Hello retransmission (valid cookie) is answered, but it does not keep a dead client's session alive.
        ConnectionManager m4(test_config());
        TestClient f({"10.3.4.4", 6100}, 0x3434);
        f.handshake(m4, start);
        TestClient retransmit = f;
        check(retransmit.hello(m4, start + seconds(14), true).accepted, "a Hello retransmission inside the cookie lifetime is answered");
        check(!m4.process(f.channel(ChannelId::Input, 1, {1}), f.ep, start + seconds(15) + milliseconds(100)).accepted && !m4.has_session(f.id),
              "...but only authenticated packets refresh liveness: the session still expired on time");
    }

    // Direction keys: a packet the server sent must not be accepted by the server (reflection).
    ConnectionManager m3(test_config());
    TestClient e({"10.4.4.4", 7000}, 0x4444);
    e.handshake(m3, start);
    m3.send(e.id, ChannelId::Control, std::vector<std::uint8_t>{1, 2, 3}, start);
    m3.update(start);
    auto out = m3.take_outgoing();
    check(!out.empty() && out[0].packet.type == MessageType::ChannelData, "the server sent a reliable message");
    Packet inner;
    check(e.open(out[0].packet, inner), "the client can verify the server's packet");
    check(!m3.process(out[0].packet, e.ep, start + milliseconds(5)).accepted, "a server packet reflected back to the server is rejected (separate direction keys)");
}

void test_authentication() {
    const std::vector<std::uint8_t> secret(32, 0x77);
    std::uint64_t unix_now = 1'000'000;
    TokenAuthenticator::Config tc;
    tc.secret = secret;
    tc.unix_time = [&] { return unix_now; };
    auto auth = std::make_shared<TokenAuthenticator>(tc);
    ConnectionConfig cfg = test_config();
    cfg.security.authenticator = auth;
    cfg.rate.auth_attempts_per_endpoint = {100.0, 100.0, true};  // only the dedicated test below limits attempts
    ConnectionManager manager(cfg);

    auto token = [&](PlayerId player, std::uint64_t ttl, std::uint64_t id) { return TokenAuthenticator::issue(secret, player, unix_now + ttl, id); };

    TestClient ok({"10.5.0.1", 100}, 1, token(555, 60, 1));
    auto r = ok.handshake(manager, start);
    check(r.session_created && ok.accept_welcome(r) && ok.player == 555 && r.player_id == 555, "a valid token logs the player in; the identity reaches both sides");
    check(manager.player_of(ok.id) == PlayerId{555} && manager.session_of_player(555) == ok.id, "the identity is bound to the session");

    TestClient none({"10.5.0.2", 100}, 2);
    none.handshake(manager, start);
    check(none.rejected == RejectReason::AuthenticationFailed && manager.active_sessions() == 1, "a login without credentials is rejected");
    TestClient junk({"10.5.0.3", 100}, 3, std::vector<std::uint8_t>(41, 0xAA));
    junk.handshake(manager, start);
    check(junk.rejected == RejectReason::AuthenticationFailed, "garbage credentials are rejected");
    auto forged_token = token(777, 60, 2);
    forged_token[3] ^= 0xFF;  // tamper with the player ID: the signature no longer matches
    TestClient forged({"10.5.0.4", 100}, 4, forged_token);
    forged.handshake(manager, start);
    check(forged.rejected == RejectReason::AuthenticationFailed && auth->stats().rejected_bad_tag == 1, "a modified token fails the signature check");
    TestClient expired({"10.5.0.5", 100}, 5, token(888, 60, 3));
    unix_now += 61;
    expired.handshake(manager, start);
    check(expired.rejected == RejectReason::AuthenticationFailed && auth->stats().rejected_expired == 1, "an expired token is rejected");
    unix_now -= 61;

    // Single use: the same token cannot start a second session (e.g. captured on the wire), but the
    // Hello retransmission of the genuine session does not consume it again.
    TestClient thief({"10.5.9.9", 200}, 6, token(555, 60, 1));
    thief.handshake(manager, start + seconds(1));
    check(thief.rejected == RejectReason::AuthenticationFailed && auth->stats().rejected_reused == 1, "a token that was already used cannot log in again");
    TestClient retransmitter = ok;
    check(retransmitter.hello(manager, start + seconds(2), true).accepted && auth->stats().accepted == 1, "a Hello retransmission is answered without consuming the token again");

    // Rejections do not reveal more than a Reject with the nonce, and cost the server no state.
    check(manager.active_sessions() == 1 && manager.pending_logins() == 0, "failed logins left no state");
    check(manager.stats().auth_rejected == 5, "rejections are counted");

    // Capacity is checked before the single-use token is spent.
    ConnectionConfig full_cfg = cfg;
    full_cfg.max_sessions = 1;
    ConnectionManager full(full_cfg);
    TestClient first({"10.6.0.1", 1}, 1, token(1, 60, 10));
    first.handshake(full, start);
    TestClient second({"10.6.0.2", 1}, 2, token(2, 60, 11));
    second.handshake(full, start);
    check(second.rejected == RejectReason::ServerFull && auth->stats().accepted == 2, "a full server rejects before spending the token");
    TestClient second_again({"10.6.0.2", 1}, 3, token(2, 60, 11));
    full.expire(start + seconds(100));
    second_again.handshake(full, start + seconds(100));
    check(second_again.has_keys, "the same token still works once capacity is available");

    // Brute-force throttle: too many login attempts from one endpoint are dropped silently.
    ConnectionConfig throttled = test_config();
    throttled.security.authenticator = auth;
    throttled.rate.auth_attempts_per_endpoint = {0.1, 5.0, true};
    throttled.rate.hello_per_endpoint = TokenBucketConfig::unlimited();  // isolate the login-attempt limiter
    ConnectionManager t(throttled);
    int rejects = 0, silent = 0;
    for (int i = 0; i < 12; ++i) {
        TestClient guess({"10.7.0.1", 100}, 1000 + static_cast<std::uint64_t>(i), std::vector<std::uint8_t>(41, static_cast<std::uint8_t>(i)));
        guess.accept_challenge(guess.hello(t, start, false));
        auto res = guess.hello(t, start, true);
        if (res.response && res.response->type == MessageType::Reject) ++rejects;
        if (res.rate_limited && !res.response) ++silent;
    }
    check(rejects == 5 && silent == 7, "credential guessing is throttled per endpoint: 5 attempts answered, 7 dropped silently");
}

void test_anonymous_and_duplicate_login() {
    const std::vector<std::uint8_t> secret(32, 0x11);
    std::uint64_t unix_now = 5000;
    TokenAuthenticator::Config tc;
    tc.secret = secret;
    tc.single_use = false;  // the same token may be presented twice: used here to model one account on two machines
    tc.unix_time = [&] { return unix_now; };
    ConnectionConfig cfg = test_config();
    cfg.security.authenticator = std::make_shared<TokenAuthenticator>(tc);
    cfg.rate.auth_attempts_per_endpoint = TokenBucketConfig::unlimited();

    {   // KickExisting: the newest login wins, the old session is told.
        ConnectionManager m(cfg);
        const auto tk = TokenAuthenticator::issue(secret, 42, unix_now + 60, 1);
        TestClient old_pc({"10.8.0.1", 1}, 1, tk), new_pc({"10.8.0.2", 1}, 2, tk);
        old_pc.handshake(m, start);
        new_pc.handshake(m, start + seconds(1));
        check(new_pc.has_keys && m.session_of_player(42) == new_pc.id && !m.has_session(old_pc.id), "KickExisting: the second login of a player replaces the first");
        auto out = m.take_outgoing();
        Packet inner;
        DisconnectMessage dm;
        bool told = false;
        for (const auto& o : out) if (o.packet.type == MessageType::Disconnect && o.endpoint == old_pc.ep && old_pc.open(o.packet, inner) && decode_disconnect_payload(inner.payload, dm)) told = dm.reason == DisconnectReason::Replaced;
        check(told, "the old session receives a sealed Disconnect(Replaced)");
        check(m.stats().duplicate_logins_replaced == 1 && m.active_sessions() == 1, "counted, and exactly one session remains");
        // The same machine logging in again (restart) is not a "duplicate": it just replaces itself.
        TestClient again({"10.8.0.2", 1}, 3, tk);
        again.handshake(m, start + seconds(2));
        check(again.has_keys && m.active_sessions() == 1 && m.stats().duplicate_logins_replaced == 1, "the same endpoint restarting does not count as a duplicate login");
    }
    {   // RejectNew: the old session stays.
        ConnectionConfig c2 = cfg;
        c2.security.duplicate_login = DuplicateLoginPolicy::RejectNew;
        ConnectionManager m(c2);
        const auto tk = TokenAuthenticator::issue(secret, 42, unix_now + 60, 1);
        TestClient a({"10.8.1.1", 1}, 1, tk), b({"10.8.1.2", 1}, 2, tk);
        a.handshake(m, start);
        b.handshake(m, start + seconds(1));
        check(b.rejected == RejectReason::AlreadyLoggedIn && m.has_session(a.id) && m.active_sessions() == 1, "RejectNew: the second login is refused and the first session stays");
    }
    {   // Anonymous guests are not deduplicated.
        ConnectionManager m(test_config());
        TestClient g1({"10.8.2.1", 1}, 1), g2({"10.8.2.2", 1}, 2);
        g1.handshake(m, start);
        g2.handshake(m, start);
        check(m.active_sessions() == 2, "anonymous guests (player 0) can have many sessions");
    }
}

void test_asynchronous_authentication() {
    auto backend = std::make_shared<DelayedAuthenticator>(milliseconds(300));
    ConnectionConfig cfg = test_config();
    cfg.security.authenticator = backend;
    cfg.security.auth_timeout = seconds(2);
    cfg.security.max_pending_auth = 2;
    cfg.rate.auth_attempts_per_endpoint = TokenBucketConfig::unlimited();
    ConnectionManager m(cfg);

    TestClient a({"10.9.0.1", 1}, 1, {7, 1});
    a.accept_challenge(a.hello(m, start, false));
    auto r = a.hello(m, start, true);
    check(r.auth_pending && !r.response && m.pending_logins() == 1 && m.active_sessions() == 0, "a slow backend: the login is pending, nothing is sent yet and no session exists");
    check(a.hello(m, start + milliseconds(100), true).auth_pending && backend->begins == 1, "Hello retransmissions during a pending login are ignored (the backend is asked once)");
    m.update(start + milliseconds(200));
    check(m.take_outgoing().empty(), "still pending before the backend answers");
    m.update(start + milliseconds(300));
    auto out = m.take_outgoing();
    check(out.size() == 1 && out[0].packet.type == MessageType::Welcome && out[0].endpoint == a.ep, "the Welcome leaves from update() once the backend says yes");
    ConnectionResult fake;
    fake.response = out[0].packet;
    check(a.accept_welcome(fake) && a.player == 7 && m.pending_logins() == 0 && m.active_sessions() == 1, "the asynchronous login produced a normal session with the player's identity");
    check(m.take_connected().size() == 1, "...announced as connected");

    // Rejected by the backend.
    TestClient bad({"10.9.0.2", 1}, 2, {8, 0});
    bad.accept_challenge(bad.hello(m, start + seconds(1), false));
    bad.hello(m, start + seconds(1), true);
    m.update(start + seconds(1) + milliseconds(400));
    out = m.take_outgoing();
    check(out.size() == 1 && out[0].packet.type == MessageType::Reject, "an asynchronous rejection becomes a Reject");

    // Timeout: the backend never answers.
    auto silent_backend = std::make_shared<DelayedAuthenticator>(hours(1));
    ConnectionConfig c2 = cfg;
    c2.security.authenticator = silent_backend;
    ConnectionManager m2(c2);
    TestClient slow({"10.9.0.3", 1}, 3, {9, 1});
    slow.accept_challenge(slow.hello(m2, start, false));
    slow.hello(m2, start, true);
    m2.update(start + seconds(1));
    check(m2.pending_logins() == 1 && m2.take_outgoing().empty(), "still waiting inside the timeout");
    m2.update(start + seconds(3));
    out = m2.take_outgoing();
    RejectMessage rj;
    check(out.size() == 1 && out[0].packet.type == MessageType::Reject && decode_reject_payload(out[0].packet.payload, rj) && rj.reason == RejectReason::AuthenticationUnavailable, "a backend that does not answer gives Reject(AuthenticationUnavailable)");
    check(silent_backend->cancels == 1 && m2.pending_logins() == 0 && m2.stats().auth_timeouts == 1, "the request was cancelled and its slot freed");

    // The pending table is bounded.
    ConnectionManager m3(c2);
    int refused = 0;
    for (int i = 0; i < 4; ++i) {
        TestClient t({"10.9.1." + std::to_string(i + 1), 1}, static_cast<std::uint64_t>(i) + 1, {1, 1});
        t.accept_challenge(t.hello(m3, start, false));
        auto res = t.hello(m3, start, true);
        if (res.response && res.response->type == MessageType::Reject) ++refused;
    }
    check(m3.pending_logins() == 2 && refused == 2, "at most max_pending_auth logins wait at once; the rest get Reject(ServerFull)");
}

void test_reliable_through_manager() {
    ConnectionManager manager(test_config());
    TestClient c({"10.0.0.1", 6000}, 7);
    c.handshake(manager, start);
    auto r1 = manager.process(c.channel(ChannelId::Control, 1, {1}), c.ep, start);
    auto r3 = manager.process(c.channel(ChannelId::Control, 3, {3}), c.ep, start);
    check(r1.delivered.size() == 1 && r3.delivered.empty(), "message 3 waits for 2");
    manager.update(start);
    auto out = manager.take_outgoing();
    check(count_type(out, MessageType::Ack) == 1, "one Ack goes out after a burst of packets");
    Packet inner;
    AckMessage ack;
    check(c.open(out[0].packet, inner) && decode_ack_payload(inner.payload, ack) && ack.entries.size() == 1 && ack.entries[0].next_expected == 2 && ack.entries[0].received_bits == 1,
          "the Ack is sealed, and reports next_expected=2 with 3 selectively acknowledged");
    auto r2 = manager.process(c.channel(ChannelId::Control, 2, {2}), c.ep, start + milliseconds(1));
    check(r2.delivered.size() == 2 && r2.delivered[0].data[0] == 2 && r2.delivered[1].data[0] == 3, "2 then 3 released in order");

    check(manager.send(c.id, ChannelId::Combat, std::vector<std::uint8_t>{9, 9}, start + milliseconds(2)) == SendStatus::Ok, "send reliable");
    manager.update(start + milliseconds(2));
    out = manager.take_outgoing();
    check(count_type(out, MessageType::ChannelData) == 1 && c.open(out[0].packet, inner), "first transmission (sealed)");
    manager.update(start + milliseconds(2) + milliseconds(300));
    out = manager.take_outgoing();
    check(count_type(out, MessageType::ChannelData) == 1 && c.open(out[0].packet, inner), "retransmitted after the RTO, as a NEW sealed packet (fresh packet number, not a replay)");
    manager.process(c.ack(ChannelId::Combat, 2, 0), c.ep, start + milliseconds(310));
    manager.update(start + seconds(5));
    check(count_type(manager.take_outgoing(), MessageType::ChannelData) == 0, "no further retransmission after the ack");
    check(manager.send(9999, ChannelId::Control, std::vector<std::uint8_t>{1}, start) == SendStatus::UnknownSession, "send to unknown session reported");
    // The largest message still fits in a sealed datagram.
    TestClient d({"10.0.0.2", 6000}, 8);
    d.handshake(manager, start);
    check(manager.send(d.id, ChannelId::Combat, std::vector<std::uint8_t>(kMaxChannelDataSize, 7), start) == SendStatus::Ok, "the largest message is accepted");
    manager.update(start);
    out = manager.take_outgoing();
    std::vector<std::uint8_t> wire;
    bool fits = false;
    for (const auto& o : out) if (o.endpoint == d.ep) fits = serialize(o.packet, wire) && wire.size() == kMaxDatagramSize;
    check(fits, "...and fills the 1200-byte datagram exactly, trailer included");
}

void test_failure_and_idle() {
    auto run_until_closed = [&](ConnectionManager& manager, TestClient& c, TimePoint begin, int max_ms, auto each_second) {
        TimePoint now = begin;
        std::size_t transmissions = 0;
        bool told = false;
        for (int i = 0; i < max_ms && manager.has_session(c.id); ++i, now += milliseconds(1)) {
            manager.update(now);
            auto out = manager.take_outgoing();
            transmissions += count_type(out, MessageType::ChannelData);
            for (const auto& o : out) {
                Packet inner; DisconnectMessage m;
                if (o.packet.type == MessageType::Disconnect && c.open(o.packet, inner) && decode_disconnect_payload(inner.payload, m)) told = m.reason == DisconnectReason::Timeout;
            }
            if (i % 1000 == 999) each_second(manager, c, now);
        }
        return std::tuple<std::size_t, bool, TimePoint>(transmissions, told, now);
    };

    // (1) A peer that is silent: closed after 1 + max_retransmits transmissions.
    {
        ConnectionConfig cfg = test_config();
        cfg.channel.reliable.max_retransmits = 4;
        cfg.idle_timeout = hours(1);  // isolate the retransmission budget from idle expiry
        ConnectionManager manager(cfg);
        TestClient c({"10.0.0.2", 7000}, 7);
        c.handshake(manager, start);
        manager.send(c.id, ChannelId::Control, std::vector<std::uint8_t>{1}, start);
        const auto [tx, told, when] = run_until_closed(manager, c, start, 20000, [](auto&, auto&, TimePoint) {});
        check(!manager.has_session(c.id) && manager.stats().sessions_failed == 1 && tx == 5, "a silent peer: closed after 1 + 4 transmissions (" + std::to_string(tx) + ")");
        check(told, "the peer is notified with a sealed Disconnect(Timeout)");
        check(when < start + seconds(9), "...within the retransmission budget (0.25 + 0.5 + 1 + 2 + 4 s of backoff)");
    }
    // (2) Forged and replayed packets are NOT proof of life: a silent peer cannot be kept alive by an attacker.
    {
        ConnectionConfig cfg = test_config();
        cfg.channel.reliable.max_retransmits = 4;
        cfg.idle_timeout = hours(1);
        ConnectionManager manager(cfg);
        TestClient c({"10.0.0.2", 7001}, 7);
        c.handshake(manager, start);
        auto genuine = c.ping(1);
        manager.process(genuine, c.ep, start);   // one real packet, then silence
        manager.send(c.id, ChannelId::Control, std::vector<std::uint8_t>{1}, start);
        TestClient forger({"10.0.0.2", 7001}, 9);
        forger.id = c.id; forger.keys = derive_session_keys(std::vector<std::uint8_t>(32, 3), true); forger.has_keys = true;
        const auto [tx, told, when] = run_until_closed(manager, c, start, 30000, [&](ConnectionManager& m, TestClient&, TimePoint now) {
            m.process(genuine, c.ep, now);                                  // replay of a genuine packet
            m.process(forger.ping(2), c.ep, now);                           // forgery
        });
        (void)tx; (void)told;
        check(!manager.has_session(c.id) && manager.stats().sessions_failed == 1 && when < start + seconds(9),
              "replays and forgeries do not count as peer activity: the dead peer is still detected");
    }
    // (3) A peer that talks but never acknowledges: bounded by max_outstanding, not retained forever.
    {
        ConnectionConfig cfg = test_config();
        cfg.channel.reliable.max_retransmits = 4;
        cfg.channel.reliable.max_outstanding = seconds(10);
        cfg.idle_timeout = hours(1);
        ConnectionManager manager(cfg);
        TestClient c({"10.0.0.2", 7002}, 7);
        c.handshake(manager, start);
        manager.send(c.id, ChannelId::Control, std::vector<std::uint8_t>{1}, start);
        std::uint32_t ping_seq = 1;
        const auto [tx, told, when] = run_until_closed(manager, c, start, 40000, [&](ConnectionManager& m, TestClient& cl, TimePoint now) {
            m.process(cl.ping(ping_seq++), cl.ep, now);                     // genuine keep-alives, never an Ack
        });
        check(!manager.has_session(c.id) && manager.stats().sessions_failed == 1, "a peer that never acknowledges is closed");
        check(when >= start + seconds(10) && when < start + seconds(11), "...at max_outstanding, not at the (much earlier) retransmission budget");
        check(tx > 5 && told, "it kept being retransmitted while alive (" + std::to_string(tx) + " transmissions), and was told why");
    }

    ConnectionManager m2(8, seconds(10));
    TestClient d({"10.0.0.3", 8000}, 7);
    d.handshake(m2, start);
    check(m2.process(d.channel(ChannelId::Input, 1, {1}), d.ep, start + seconds(9) + milliseconds(999)).accepted, "a packet just before the idle timeout is accepted (and refreshes the session)");
    check(!m2.process(d.channel(ChannelId::Input, 2, {1}), d.ep, start + seconds(20) + milliseconds(1)).accepted && !m2.has_session(d.id), "after the idle timeout the session is dead even if no sweep ran");
}

void test_reply_loops_and_ignored_messages() {
    ConnectionManager manager(test_config());
    TestClient c({"10.0.0.4", 9000}, 7);
    c.handshake(manager, start);
    for (auto type : {MessageType::Error, MessageType::Echo, MessageType::Welcome, MessageType::DisconnectAck, MessageType::Challenge, MessageType::Reject}) {
        for (auto payload : {std::vector<std::uint8_t>{}, std::vector<std::uint8_t>(8, 1), std::vector<std::uint8_t>(64, 2)}) {
            Packet p;
            p.type = type;
            p.sequence = 5;
            p.payload = payload;
            check(!manager.process(p, c.ep, start).response, std::string("no reply to message type ") + std::to_string(static_cast<int>(type)));
        }
    }
    // The server never sends Error any more: malformed or unauthenticated input is dropped in silence.
    Packet junk;
    junk.type = MessageType::ChannelData;
    junk.payload = std::vector<std::uint8_t>(40, 0xEE);
    check(!manager.process(junk, c.ep, start).response, "junk session packet: no reply");
    Packet short_hello;
    short_hello.type = MessageType::Hello;
    short_hello.payload = std::vector<std::uint8_t>(20, 1);
    check(!manager.process(short_hello, c.ep, start).response, "a Hello below the 64-byte minimum gets no reply");
}

std::vector<std::uint8_t> wire_bytes(const Packet& p) {
    std::vector<std::uint8_t> bytes;
    serialize(p, bytes);
    return bytes;
}

void test_admission_and_rate_limiting() {
    using Adm = ConnectionManager::Admission;
    ConnectionConfig cfg = test_config();
    cfg.rate.session_packets = {10.0, 5.0, true};
    cfg.rate.session_bytes = {1000.0, 2000.0, true};
    cfg.rate.hello_per_endpoint = {1.0, 3.0, true};
    cfg.rate.hello_slots = 4096;
    cfg.rate.hello_global = {1.0, 4.0, true};
    cfg.rate.verify_global = TokenBucketConfig::unlimited();
    ConnectionManager manager(cfg);

    // --- Hello: limited per endpoint in a fixed-size table; other endpoints unaffected.
    TestClient h({"10.4.4.4", 4444}, 0xFEED);
    const auto hello_bytes = wire_bytes(h.hello_packet(false));
    int admitted = 0, hello_limited = 0;
    for (int i = 0; i < 10; ++i) {
        const auto verdict = manager.admit_datagram(h.ep, hello_bytes, start);
        admitted += verdict == Adm::Process;
        hello_limited += verdict == Adm::DropHelloLimited;
    }
    check(admitted == 3 && hello_limited == 7, "per-endpoint Hello limit: 3 admitted (burst), 7 dropped");
    check(manager.admit_datagram(NetworkEndpoint{"10.4.4.5", 4444}, hello_bytes, start) == Adm::Process, "another endpoint is unaffected");
    check(manager.stats().hello_endpoint_limited == 7, "limited Hellos counted");
    check(manager.admit_datagram(h.ep, hello_bytes, start + seconds(1)) == Adm::Process, "the endpoint recovers after waiting");

    // --- Malformed and unsolicited datagrams cost no state at all.
    check(manager.admit_datagram(h.ep, std::vector<std::uint8_t>(5, 1), start) == Adm::DropMalformed, "too short: malformed");
    auto bad_magic = hello_bytes; bad_magic[0] = 'X';
    check(manager.admit_datagram(h.ep, bad_magic, start) == Adm::DropMalformed, "bad magic: malformed");
    auto bad_version = hello_bytes; bad_version[4] = 2;
    check(manager.admit_datagram(h.ep, bad_version, start) == Adm::DropMalformed, "old protocol version: malformed");
    Packet ping; ping.type = MessageType::Ping; ping.payload = std::vector<std::uint8_t>(24, 1);
    Packet data; data.type = MessageType::ChannelData; data.payload = std::vector<std::uint8_t>(40, 2);
    std::size_t unsolicited = 0;
    for (int i = 0; i < 2000; ++i) {
        const NetworkEndpoint stranger{"192.0.2." + std::to_string(i % 250 + 1), static_cast<std::uint16_t>(2000 + i)};
        unsolicited += manager.admit_datagram(stranger, wire_bytes(i % 2 ? ping : data), start) == Adm::DropUnsolicited;
    }
    check(unsolicited == 2000, "session packets from endpoints without a session are dropped at the door");
    check(manager.tracked_endpoints() == 0 && manager.active_sessions() == 0, "...and left no per-sender state");

    // --- A real session: its packets pass admission; the verification budget bounds tag checks globally.
    TestClient c({"10.5.5.1", 5000}, 1);
    c.handshake(manager, start + seconds(2));
    check(c.has_keys, "client connected");
    check(manager.admit_datagram(c.ep, wire_bytes(c.ping(1)), start + seconds(2)) == Adm::Process, "a session endpoint's packets are admitted");
    ConnectionConfig tight = cfg;
    tight.rate.verify_global = {100.0, 5.0, true};
    ConnectionManager guarded(tight);
    TestClient g({"10.5.5.2", 5000}, 2);
    g.handshake(guarded, start);
    int pass = 0, shed = 0;
    for (int i = 0; i < 50; ++i) {
        const auto verdict = guarded.admit_datagram(g.ep, wire_bytes(g.ping(static_cast<std::uint32_t>(i))), start);
        pass += verdict == Adm::Process;
        shed += verdict == Adm::DropVerificationShed;
    }
    check(pass == 5 && shed == 45 && guarded.stats().verification_shed == 45, "the global verification budget bounds the tag checks (CPU guard)");

    // --- Per-session limits apply AFTER the tag; forged packets cannot spend them.
    ConnectionManager session_limited(cfg);
    TestClient v({"10.6.6.6", 6000}, 3);
    v.handshake(session_limited, start);
    TestClient forger({"10.6.6.6", 6000}, 4);
    forger.id = v.id; forger.keys = derive_session_keys(std::vector<std::uint8_t>(32, 9), true); forger.has_keys = true;
    for (int i = 0; i < 5000; ++i) session_limited.process(forger.channel(ChannelId::Input, static_cast<std::uint32_t>(i + 1), {1}), v.ep, start);
    check(session_limited.stats().tag_failures == 5000 && session_limited.stats().session_rate_limited == 0, "5000 forged packets naming the victim failed the tag and spent none of its budget");
    int accepted = 0, over = 0;
    for (std::uint32_t i = 1; i <= 100; ++i) {
        auto r = session_limited.process(v.channel(ChannelId::Input, i, {1}), v.ep, start);
        accepted += r.accepted;
        over += r.rate_limited;
    }
    check(accepted == 5 && over == 95, "the genuine client then gets its full per-session burst (5 packets) and the rest is limited (" + std::to_string(accepted) + "/" + std::to_string(over) + ")");
    check(session_limited.stats().session_rate_limited == 95 && session_limited.stats().tag_failures == 5000, "limited packets are counted separately from tag failures");
    check(session_limited.process(v.channel(ChannelId::Input, 200, {1}), v.ep, start + seconds(1)).accepted, "the session recovers after waiting");
    // byte bucket: burst 2000 bytes, each datagram ~712 bytes
    ConnectionManager bytes_m(cfg);
    TestClient bt({"10.7.7.7", 7000}, 5);
    bt.handshake(bytes_m, start);
    int big_ok = 0;
    for (std::uint32_t i = 1; i <= 4; ++i) big_ok += bytes_m.process(bt.channel(ChannelId::Input, i, std::vector<std::uint8_t>(650, 1)), bt.ep, start).accepted;
    check(big_ok == 2, "the byte limit applies per session (2 of 4 large packets)");

    // --- Global session-creation limit applies to cookie-validated Hellos only.
    int created = 0;
    for (std::uint16_t i = 0; i < 8; ++i) {
        TestClient t({"10.8.8.8", static_cast<std::uint16_t>(5000 + i)}, 100u + i);
        auto r = t.handshake(manager, start + seconds(10));
        created += r.session_created;
        if (!r.session_created && !r.response) check(r.rate_limited, "the global limit is silent");
    }
    check(created == 4, "global limit: burst of 4 new sessions, the rest refused silently");
}

void test_statistics_and_shutdown() {
    ConnectionManager manager(test_config());
    TestClient c({"10.0.0.5", 5100}, 9);
    c.handshake(manager, start);
    manager.send(c.id, ChannelId::Control, std::vector<std::uint8_t>{1}, start);
    manager.update(start);
    manager.update(start + milliseconds(300));
    manager.take_outgoing();
    check(manager.aggregate_channel_stats().reliable.retransmissions == 1, "live session counted");
    manager.process(c.disconnect(), c.ep, start + seconds(1));
    check(!manager.has_session(c.id) && manager.aggregate_channel_stats().reliable.retransmissions == 1 && manager.aggregate_channel_stats().reliable.first_transmissions == 1,
          "counters survive the end of the session");

    ConnectionManager m(test_config());
    for (std::uint16_t i = 0; i < 5; ++i) { TestClient t({"10.6.6.6", static_cast<std::uint16_t>(6000 + i)}, 50u + i); t.handshake(m, start); }
    m.close_all(DisconnectReason::ServerShutdown);
    auto out = m.take_outgoing();
    check(m.active_sessions() == 0 && count_type(out, MessageType::Disconnect) == 5, "close_all notifies every peer");

    // Dirty-path latency: an ack must not wait for the next timer scan.
    ConnectionManager m2(test_config());
    TestClient d({"10.0.0.9", 9100}, 7);
    d.handshake(m2, start);
    m2.update(start);
    m2.take_outgoing();
    m2.process(d.channel(ChannelId::Control, 1, {1}), d.ep, start + milliseconds(1));
    m2.update(start + milliseconds(1));
    check(count_type(m2.take_outgoing(), MessageType::Ack) == 1, "ack leaves immediately, without waiting for the next timer scan");
}

void test_fuzz() {
    ConnectionConfig cfg = test_config();
    cfg.max_sessions = 16;
    cfg.rate = RateLimitConfig::unlimited();
    ConnectionManager manager(cfg);
    // a few real sessions to attack
    std::vector<TestClient> real;
    for (std::uint16_t i = 0; i < 4; ++i) { real.emplace_back(NetworkEndpoint{"10.7.7.1", static_cast<std::uint16_t>(100 + i)}, 900u + i); real.back().handshake(manager, start); }
    Rng rng(99);
    TimePoint now = start;
    std::size_t forged_accepted = 0;
    for (int i = 0; i < 200000; ++i) {
        Packet p;
        p.type = static_cast<MessageType>(1 + rng.next() % 11);
        p.sequence = static_cast<std::uint32_t>(rng.next());
        const auto len = rng.next() % 60;
        for (std::uint64_t k = 0; k < len; ++k) p.payload.push_back(static_cast<std::uint8_t>(rng.next()));
        NetworkEndpoint ep{"10.7.7.1", static_cast<std::uint16_t>(100 + rng.next() % 6)};
        if (rng.next() % 3 == 0 && p.payload.size() >= 8 + kTrailerSize) {  // aim at a real session with a bogus trailer
            const auto& victim = real[rng.next() % real.size()];
            for (int k = 0; k < 8; ++k) p.payload[static_cast<std::size_t>(k)] = static_cast<std::uint8_t>(victim.id >> (56 - 8 * k));
            ep = victim.ep;
        }
        now += microseconds(rng.next() % 2000);
        const auto r = manager.process(p, ep, now);
        if (r.accepted && (p.type == MessageType::ChannelData || p.type == MessageType::Ack || p.type == MessageType::Disconnect || p.type == MessageType::Ping)) ++forged_accepted;
        if (r.response && (carries_trailer(r.response->type) || r.response->type == MessageType::Echo)) check(p.type == MessageType::Ping, "only a verified Ping can produce an Echo");
        if (i % 50 == 0) { manager.update(now); manager.take_outgoing(); manager.take_connected(); }
        if (manager.active_sessions() > 16) { check(false, "session table exceeded its capacity"); break; }
    }
    check(forged_accepted == 0, "200000 random packets, many aimed at real sessions: none was accepted without a valid tag");
    for (auto& c : real) check(manager.process(c.ping(1), c.ep, now).accepted || !manager.has_session(c.id), "real sessions are still usable (or expired by idleness), never corrupted");
}

} // namespace

int main() {
    test_handshake_and_session_lifecycle();
    test_capacity_and_restart();
    test_cookies();
    test_anti_amplification_and_spoofed_flood();
    test_packet_authentication_and_replay();
    test_authentication();
    test_anonymous_and_duplicate_login();
    test_asynchronous_authentication();
    test_reliable_through_manager();
    test_failure_and_idle();
    test_reply_loops_and_ignored_messages();
    test_admission_and_rate_limiting();
    test_statistics_and_shutdown();
    test_fuzz();
    if (failures == 0) std::cout << "All DWE connection manager tests passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
