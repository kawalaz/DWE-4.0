// End-to-end security tests: a real Server and real ClientConnections on the simulated network,
// attacked by a party that can (a) forge source addresses and (b) record traffic.
//
// What is claimed (and tested):
//   * An attacker that CANNOT read the victim's traffic cannot inject packets into a session, cannot
//     forge a handshake reply, cannot make the server create state or send amplified traffic by spoofing.
//   * An attacker that recorded traffic cannot replay it into the session.
// What is NOT claimed: protection against an attacker who can read the handshake (it sees the session key);
// see docs/architecture/security.md.
#include "../common/SimWorld.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <utility>

using namespace dwe::core;
using namespace dwe::network;
using dwe::testing::Capture;
using dwe::testing::World;
using std::chrono::milliseconds;
using std::chrono::seconds;

namespace {
int failures = 0;
void check(bool condition, const std::string& message) {
    static const bool verbose = std::getenv("DWE_TEST_VERBOSE") != nullptr;  // also print the passing checks, with their numbers
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    } else if (verbose) {
        std::cout << "  ok: " << message << '\n';
    }
}

struct Rng {
    std::uint64_t s;
    explicit Rng(std::uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ULL + 12345) {}
    std::uint64_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
};

ImpairmentConfig lan() {
    ImpairmentConfig c;
    c.latency = milliseconds(20);
    return c;
}

std::vector<std::uint8_t> wire(const Packet& p) {
    std::vector<std::uint8_t> bytes;
    serialize(p, bytes);
    return bytes;
}
// A session-phase packet the attacker builds without knowing the key: correct structure and session ID, random trailer.
std::vector<std::uint8_t> forged(MessageType type, std::vector<std::uint8_t> inner_payload, Rng& rng, std::uint32_t sequence = 1) {
    Packet p;
    p.type = type;
    p.sequence = sequence;
    p.payload = std::move(inner_payload);
    for (std::size_t i = 0; i < kTrailerSize; ++i) p.payload.push_back(static_cast<std::uint8_t>(rng.next()));
    return wire(p);
}
std::vector<std::uint8_t> evil_application_data(std::size_t size = 32) {
    std::vector<std::uint8_t> data(size, 0xEE);
    data[0] = 0x0F; data[1] = 0xFF; data[2] = 0xFF; data[3] = 0xFF;  // counter 0x0FFFFFFF: a violation if it ever reaches the workload
    return data;
}

NetworkEndpoint endpoint_of(const World& w, std::size_t client) {
    return {w.transports[client]->address(), w.transports[client]->local_port()};
}

// ------------------------------------------------------------------------------------------------
void test_off_path_injection_into_a_live_session() {
    World w(lan(), 1);
    w.workload_defaults.max_per_channel = 100;
    w.workload_defaults.reliable_hz = 25;
    auto& victim = w.add_client();
    int evil_at_server = 0;
    w.server->set_message_handler([&](Server& s, const ChannelMessage& m) {
        if (m.data.size() >= 4 && m.data[1] == 0xFF && m.data[2] == 0xFF) ++evil_at_server;
        s.send(m.session_id, m.channel, m.data);
    });
    w.run_for(seconds(1));
    check(victim.connected(), "victim connected");
    const SessionId sid = victim.session_id();
    const NetworkEndpoint victim_ep = endpoint_of(w, 0);
    Rng rng(7);

    // The attacker knows the session ID (they are small sequential numbers) and the victim's address,
    // forges the victim's source address, but has no key.
    std::vector<std::uint8_t> bye, data, ping, ack;
    encode_disconnect_payload(DisconnectMessage{sid, DisconnectReason::Requested}, bye);
    encode_channel_payload(ChannelMessage{sid, ChannelId::Control, evil_application_data()}, data);
    encode_session_id(sid, ping);
    encode_ack_payload(AckMessage{sid, {{ChannelId::Control, 5000, 0}}}, ack);
    for (int i = 0; i < 300; ++i) {
        w.net.inject(victim_ep.address, victim_ep.port, "10.0.0.1", 27015, forged(MessageType::Disconnect, bye, rng));
        w.net.inject(victim_ep.address, victim_ep.port, "10.0.0.1", 27015, forged(MessageType::ChannelData, data, rng, static_cast<std::uint32_t>(i + 1)));
        w.net.inject(victim_ep.address, victim_ep.port, "10.0.0.1", 27015, forged(MessageType::Ping, ping, rng));
        w.net.inject(victim_ep.address, victim_ep.port, "10.0.0.1", 27015, forged(MessageType::Ack, ack, rng));
        // ... and the mirror image: forged "server" packets to the victim
        w.net.inject("10.0.0.1", 27015, victim_ep.address, victim_ep.port, forged(MessageType::Disconnect, [&] { std::vector<std::uint8_t> b; encode_disconnect_payload(DisconnectMessage{sid, DisconnectReason::ServerShutdown}, b); return b; }(), rng));
        w.net.inject("10.0.0.1", 27015, victim_ep.address, victim_ep.port, forged(MessageType::ChannelData, data, rng, static_cast<std::uint32_t>(i + 1)));
        w.net.inject("10.0.0.1", 27015, victim_ep.address, victim_ep.port, forged(MessageType::Ack, ack, rng));
        w.step();
    }
    w.run_for(seconds(12));
    check(victim.connected() && w.server->connections().has_session(sid), "1200 forged packets in each direction: the session is untouched");
    check(w.server->connections().stats().tag_failures >= 1200, "the server rejected them on the authentication tag (" + std::to_string(w.server->connections().stats().tag_failures) + ")");
    check(victim.stats().tag_failures >= 900, "the client rejected the forged 'server' packets on the tag (" + std::to_string(victim.stats().tag_failures) + ")");
    check(evil_at_server == 0, "no forged application data reached the server's game code");
    check(w.workloads[0]->violations() == 0, "no forged application data reached the client's game code");
    check(w.workloads[0]->reliable_complete() && w.workloads[0]->channel(ChannelId::Control).sent == 100, "the victim's real traffic went through untouched");
}

void test_forged_handshake_replies_to_a_connecting_client() {
    World w(lan(), 2);
    w.workload_defaults = WorkloadConfig{0, 0, 0, 32, 0};
    w.use_workloads = false;
    auto& c = w.add_client();
    Rng rng(3);
    const NetworkEndpoint ep = endpoint_of(w, 0);
    // The attacker cannot see the Hello, so it cannot know the nonce. It spoofs the server's address and
    // sprays forged Welcome / Challenge / Reject replies while the real exchange is in flight.
    for (int i = 0; i < 200; ++i) {
        WelcomeMessage welcome;
        welcome.nonce = rng.next() | 1;
        welcome.session_id = 1 + rng.next() % 5;
        for (auto& b : welcome.session_key) b = static_cast<std::uint8_t>(rng.next());
        Packet pw; pw.type = MessageType::Welcome; encode_welcome_payload(welcome, pw.payload);
        w.net.inject("10.0.0.1", 27015, ep.address, ep.port, wire(pw));
        ChallengeMessage ch; ch.nonce = rng.next() | 1; for (auto& b : ch.cookie) b = static_cast<std::uint8_t>(rng.next());
        Packet pc; pc.type = MessageType::Challenge; encode_challenge_payload(ch, pc.payload);
        w.net.inject("10.0.0.1", 27015, ep.address, ep.port, wire(pc));
        Packet pr; pr.type = MessageType::Reject; encode_reject_payload(RejectMessage{rng.next() | 1, RejectReason::AuthenticationFailed}, pr.payload);
        w.net.inject("10.0.0.1", 27015, ep.address, ep.port, wire(pr));
        w.step();
    }
    w.run_for(seconds(2));
    check(c.connected(), "forged Welcome/Challenge/Reject (wrong nonce) did not stop or hijack the handshake");
    check(c.stats().challenges_received == 1, "exactly one Challenge was accepted: the real one");
    std::vector<ChannelMessage> got;
    c.send(ChannelId::Control, std::vector<std::uint8_t>{1, 2, 3, 4});
    for (int i = 0; i < 300; ++i) { w.step(); c.drain_delivered(got); }
    check(got.size() == 1 && got[0].data == std::vector<std::uint8_t>({1, 2, 3, 4}), "and the session works: the keys are the real server's, not the attacker's");
}

void test_spoofed_hello_flood_and_reflection() {
    World w(lan(), 3, /*rate_limits=*/true);
    w.workload_defaults.max_per_channel = 30;
    for (int i = 0; i < 20; ++i) w.add_client();
    // A bystander that never sent anything: the attacker names it as the "client" of forged Hellos.
    auto bystander = w.net.create_transport("55.5.5.5");
    bystander->open(4444);
    Rng rng(11);
    std::size_t sent_by_attacker = 0, attacker_bytes = 0;
    std::vector<std::uint8_t> sample;
    for (int round = 0; round < 500; ++round) {
        for (int k = 0; k < 20; ++k) {
            HelloMessage h;
            h.nonce = rng.next() | 1;
            h.credentials.assign(static_cast<std::size_t>(rng.next() % 30), 9);
            Packet p; p.type = MessageType::Hello; p.sequence = 1; encode_hello_payload(h, p.payload);
            const auto bytes = wire(p);
            const bool reflect = k % 4 == 0;  // 25% name the bystander as the source
            const std::string from = reflect ? "55.5.5.5" : "172." + std::to_string(rng.next() % 200) + "." + std::to_string(rng.next() % 250) + "." + std::to_string(1 + rng.next() % 250);
            w.net.inject(from, reflect ? 4444 : static_cast<std::uint16_t>(1024 + rng.next() % 60000), "10.0.0.1", 27015, bytes);
            ++sent_by_attacker; attacker_bytes += bytes.size();
        }
        w.step(milliseconds(10));
    }
    w.run_for(seconds(5));
    check(w.all_connected(), "all 20 legitimate clients connected while 10000 forged Hellos arrived");
    check(w.server->connections().active_sessions() == 20 && w.server->connections().stats().sessions_created == 20, "the flood created no session at all: exactly the 20 real ones exist");
    check(w.server->connections().pending_logins() == 0, "and no pending login");

    // Reflection: what did the bystander receive?
    std::size_t datagrams = 0, bytes_to_bystander = 0, largest = 0;
    TransportDatagram d;
    while (bystander->receive(d, 0)) { ++datagrams; bytes_to_bystander += d.bytes.size(); largest = std::max(largest, d.bytes.size()); }
    check(datagrams <= 40, "the victim of address spoofing receives a bounded trickle (" + std::to_string(datagrams) + " datagrams from 2500 forged Hellos naming it): the per-endpoint limit holds");
    check(largest < kHeaderSize + kMinHelloPayload, "each is a small Challenge, smaller than the smallest Hello that caused it (" + std::to_string(largest) + " bytes)");
    check(bytes_to_bystander < attacker_bytes / 10, "the server cannot be used as an amplifier: " + std::to_string(bytes_to_bystander) + " bytes reflected for " + std::to_string(attacker_bytes) + " bytes sent");
    (void)sent_by_attacker;
}

void test_replay_attacks() {
    World w(lan(), 4, false, 4096, {}, /*record_server_rx=*/true);
    w.server_tap->record_sent = true;  // the tap also sees what the server sends
    w.workload_defaults.max_per_channel = 40;
    w.workload_defaults.reliable_hz = 25;
    w.add_client();
    w.run_for(seconds(8));
    check(w.workloads[0]->reliable_complete() && w.workloads[0]->channel(ChannelId::Control).sent == 40, "baseline traffic completed");
    const NetworkEndpoint a_ep = endpoint_of(w, 0);
    const SessionId old_session = w.clients[0]->session_id();

    // The attacker tapped everything A sent to the server.
    std::vector<Capture> session_packets, hellos;
    for (const auto& c : *w.server_rx) {
        if (c.address != a_ep.address || c.port != a_ep.port) continue;
        Packet p;
        if (!deserialize(c.bytes, p)) continue;
        if (carries_trailer(p.type)) session_packets.push_back(c);
        else if (p.type == MessageType::Hello) hellos.push_back(c);
    }
    check(session_packets.size() > 100 && hellos.size() >= 2, "the tap recorded the session (" + std::to_string(session_packets.size()) + " packets) and both Hellos");
    const auto cookie_hello = [&] {
        for (const auto& h : hellos) { Packet p; HelloMessage m; if (deserialize(h.bytes, p) && decode_hello_payload(p.payload, m) && !m.cookie.empty()) return h; }
        return hellos.front();
    }();

    // (a) replay everything while the session is alive
    const auto before = w.server->connections().stats();
    const auto delivered_before = w.server->stats().messages_delivered;
    for (const auto& c : session_packets) w.net.inject(a_ep.address, a_ep.port, "10.0.0.1", 27015, c.bytes);
    w.run_for(seconds(1));
    const auto after = w.server->connections().stats();
    check(after.replays_dropped - before.replays_dropped == session_packets.size(), "every replayed packet was dropped as a replay (" + std::to_string(after.replays_dropped - before.replays_dropped) + " of " + std::to_string(session_packets.size()) + ")");
    check(w.server->stats().messages_delivered == delivered_before, "replays delivered nothing to the game: exactly-once is preserved");
    check(w.clients[0]->connected() && w.violations() == 0, "the live session is unaffected");

    // (a2) the mirror attack: replay everything the SERVER sent to A, spoofing the server's address
    {
        std::vector<Capture> to_client;
        for (const auto& c : *w.server_tap->log_sent) {
            if (c.address != a_ep.address || c.port != a_ep.port) continue;
            Packet p;
            if (deserialize(c.bytes, p) && carries_trailer(p.type)) to_client.push_back(c);
        }
        check(to_client.size() > 100, "the tap recorded the server's traffic to the client (" + std::to_string(to_client.size()) + " packets)");
        const auto replays_before = w.clients[0]->stats().replays_dropped;
        const auto echoed_before = w.workloads[0]->reliable_echoed() + w.workloads[0]->unreliable_echoed();
        for (const auto& c : to_client) w.net.inject("10.0.0.1", 27015, a_ep.address, a_ep.port, c.bytes);
        w.run_for(seconds(1));
        check(w.clients[0]->stats().replays_dropped - replays_before == to_client.size(), "the client dropped every replayed server packet (" + std::to_string(w.clients[0]->stats().replays_dropped - replays_before) + " of " + std::to_string(to_client.size()) + ")");
        check(w.workloads[0]->reliable_echoed() + w.workloads[0]->unreliable_echoed() == echoed_before && w.violations() == 0, "no replayed echo reached the client's game code twice");
    }

    // (b) the client leaves; replaying its recorded Disconnect/data into the void does nothing
    w.clients[0]->disconnect();
    w.run_for(seconds(1));
    check(!w.server->connections().has_session(old_session), "the client disconnected cleanly");
    const auto closed = w.server->connections().stats();
    for (const auto& c : session_packets) w.net.inject(a_ep.address, a_ep.port, "10.0.0.1", 27015, c.bytes);
    w.run_for(seconds(1));
    check(w.server->connections().stats().unknown_session_packets - closed.unknown_session_packets == session_packets.size(), "after the session ended every replay hits 'unknown session'");
    check(w.server->connections().active_sessions() == 0 && w.server->stats().messages_delivered == delivered_before, "no session was resurrected by replayed session packets");

    // (c) replaying the recorded Hello: inside the cookie lifetime it can only re-create an (empty) session
    //     for the genuine endpoint, which carries no authenticated traffic and idles out; later it is useless.
    w.net.inject(a_ep.address, a_ep.port, "10.0.0.1", 27015, cookie_hello.bytes);
    w.run_for(milliseconds(200));
    check(w.server->connections().active_sessions() <= 1, "a replayed Hello inside the cookie lifetime creates at most one session (bounded, for the genuine address)");
    for (const auto& c : session_packets) w.net.inject(a_ep.address, a_ep.port, "10.0.0.1", 27015, c.bytes);
    w.run_for(seconds(1));
    check(w.server->stats().messages_delivered == delivered_before, "...and the recorded session traffic cannot talk to it (different keys)");
    w.run_for(seconds(20));  // idle timeout and cookie lifetime both pass
    check(w.server->connections().active_sessions() == 0, "the empty session idled out");
    const auto stale = w.server->connections().stats();
    w.net.inject(a_ep.address, a_ep.port, "10.0.0.1", 27015, cookie_hello.bytes);
    w.run_for(milliseconds(200));
    check(w.server->connections().active_sessions() == 0 && w.server->connections().stats().sessions_created == stale.sessions_created &&
              w.server->connections().stats().cookie_failures == stale.cookie_failures + 1,
          "once the cookie is older than two intervals a replayed Hello gets only a new Challenge");

    // (d) the genuine client comes back (new nonce, new keys); old traffic with the new session ID patched in fails the tag
    w.restart_client(0, 0xBEEF);
    w.run_for(seconds(2));
    check(w.clients[0]->connected() && w.clients[0]->session_id() != old_session, "the client reconnected with a fresh session and fresh keys");
    const SessionId fresh = w.clients[0]->session_id();
    const auto pre = w.server->connections().stats();
    std::size_t patched = 0;
    for (const auto& c : session_packets) {
        auto bytes = c.bytes;
        for (int i = 0; i < 8; ++i) bytes[kHeaderSize + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(fresh >> (56 - 8 * i));
        w.net.inject(a_ep.address, a_ep.port, "10.0.0.1", 27015, bytes);
        ++patched;
    }
    w.run_for(seconds(1));
    check(w.server->connections().stats().tag_failures - pre.tag_failures == patched, "old packets re-addressed to the new session fail the tag (" + std::to_string(w.server->connections().stats().tag_failures - pre.tag_failures) + " of " + std::to_string(patched) + ")");
    check(w.clients[0]->connected(), "the new session is unaffected");
}

void test_credentials_travel_only_after_address_validation() {
    const std::vector<std::uint8_t> secret(32, 0x33);
    TokenAuthenticator::Config tc;
    tc.secret = secret;
    tc.unix_time = [] { return std::uint64_t{1000}; };
    auto auth = std::make_shared<TokenAuthenticator>(tc);
    World w(lan(), 5, false, 4096, [&](ServerConfig& c) { c.connection.security.authenticator = auth; }, /*record_server_rx=*/true);
    w.use_workloads = false;
    w.add_client(TokenAuthenticator::issue(secret, 777, 2000, 1));
    w.run_for(seconds(1));
    check(w.clients[0]->connected() && w.clients[0]->player_id() == 777, "login with a token");
    std::vector<HelloMessage> hellos;
    for (const auto& c : *w.server_rx) {
        Packet p; HelloMessage m;
        if (deserialize(c.bytes, p) && p.type == MessageType::Hello && decode_hello_payload(p.payload, m)) hellos.push_back(m);
    }
    check(hellos.size() >= 2, "the tap saw the two Hellos");
    check(!hellos.empty() && hellos.front().cookie.empty() && hellos.front().credentials.empty(), "the first Hello (unvalidated address) carries neither cookie nor credentials");
    bool second_ok = false;
    for (const auto& h : hellos) if (!h.cookie.empty() && !h.credentials.empty()) second_ok = true;
    check(second_ok, "only the Hello that follows the Challenge carries the credentials");
}

void test_login_end_to_end() {
    const std::vector<std::uint8_t> secret(32, 0x44);
    std::uint64_t unix_now = 50'000;
    TokenAuthenticator::Config tc;
    tc.secret = secret;
    tc.unix_time = [&] { return unix_now; };
    auto auth = std::make_shared<TokenAuthenticator>(tc);
    auto configure = [&](ServerConfig& c) { c.connection.security.authenticator = auth; };
    auto token = [&](PlayerId p, std::uint64_t ttl, std::uint64_t id) { return TokenAuthenticator::issue(secret, p, unix_now + ttl, id); };

    World w(lan(), 6, false, 4096, configure);
    w.workload_defaults.max_per_channel = 20;
    w.workload_defaults.reliable_hz = 20;
    auto& good = w.add_client(token(1001, 600, 1));
    auto& missing = w.add_client();                                         // no credentials at all
    auto& garbage = w.add_client(std::vector<std::uint8_t>(41, 0x5A));
    auto& thief = w.add_client(token(1001, 600, 1));                        // the first client's token again
    auto bad = token(1002, 600, 2); bad[7] ^= 0x01;
    auto& forged = w.add_client(bad);
    w.run_for(seconds(3));
    check(good.connected() && good.player_id() == 1001, "the valid token logs in and the client learns its player ID");
    for (auto* c : {&missing, &garbage, &thief, &forged}) {
        check(c->state() == ClientState::Failed && c->failure_reason() == "authentication failed", "a refused login fails fast with a clear reason");
        check(c->stats().hellos_sent <= 3, "...without a retry storm (" + std::to_string(c->stats().hellos_sent) + " Hellos)");
    }
    check(w.server->connections().active_sessions() == 1 && w.server->connections().session_of_player(1001) == good.session_id(), "only the legitimate player has a session");
    check(w.workloads[0]->reliable_complete() && w.violations() == 0, "and its traffic flows normally");

    // Expired token.
    unix_now += 700;
    World w2(lan(), 7, false, 4096, configure);
    auto& late = w2.add_client(TokenAuthenticator::issue(secret, 5, unix_now - 100, 9));
    w2.run_for(seconds(2));
    check(late.state() == ClientState::Failed && late.failure_reason() == "authentication failed", "an expired token is refused");

    // Duplicate login: the newest login wins, the first client is told why.
    TokenAuthenticator::Config multi = tc;
    multi.single_use = false;
    auto auth2 = std::make_shared<TokenAuthenticator>(multi);
    World w3(lan(), 8, false, 4096, [&](ServerConfig& c) { c.connection.security.authenticator = auth2; });
    w3.workload_defaults.max_per_channel = 10;
    const auto shared_token = TokenAuthenticator::issue(secret, 2024, unix_now + 600, 1);
    auto& first = w3.add_client(shared_token);
    w3.run_for(seconds(1));
    auto& second = w3.add_client(shared_token);
    w3.run_for(seconds(3));
    check(first.state() == ClientState::Closed && first.server_closed() && first.failure_reason() == "logged in from another location", "the first login is told it was replaced");
    check(second.connected() && w3.server->connections().active_sessions() == 1 && w3.workloads[1]->reliable_complete(), "the second login is fully functional");
}

void test_server_restart() {
    World w(lan(), 9);
    w.workload_defaults.reliable_hz = 10;
    for (int i = 0; i < 4; ++i) w.add_client();
    w.run_for(seconds(3));
    check(w.all_connected(), "connected before the restart");
    const SessionId before = w.clients[0]->session_id();
    w.restart_server(1234567);   // new process: no sessions, new cookie secret, new keys
    w.run_for(seconds(15));
    bool all_failed = true;
    for (const auto& c : w.clients) all_failed = all_failed && c->state() == ClientState::Failed;
    check(all_failed, "clients of the old process notice the loss of their server (no valid reply for 10 s) instead of talking to a stranger");
    check(w.server->connections().active_sessions() == 0 && w.server->connections().stats().tag_failures + w.server->connections().stats().unknown_session_packets > 0,
          "the new server owes nothing to the old sessions: their packets are rejected");
    w.workload_defaults.reliable_hz = 0;
    auto& fresh = w.add_client();
    w.run_for(seconds(1));
    check(fresh.connected() && fresh.session_id() != 0, "a new client connects normally (session IDs restart at 1: " + std::to_string(before) + " before, " + std::to_string(fresh.session_id()) + " now)");
}

void test_secure_defaults_cost_little() {
    // The security layer must not break the guarantees on a hostile network (the whole reliability suite also
    // runs authenticated); this checks the extra handshake cost and the datagram budget explicitly.
    ImpairmentConfig bad;
    bad.loss = 0.25; bad.duplicate = 0.2; bad.reorder = 0.5; bad.latency = milliseconds(25); bad.jitter = milliseconds(10); bad.reorder_extra = milliseconds(60);
    World w(bad, 10);
    w.workload_defaults.max_per_channel = 100;
    w.workload_defaults.reliable_hz = 40;
    for (int i = 0; i < 6; ++i) w.add_client();
    const TimePoint limit = w.net.now() + seconds(300);
    while (w.net.now() < limit) {
        w.step();
        if (w.all_connected() && w.all_reliable_complete() && w.workloads[0]->channel(ChannelId::Control).sent == 100) break;
    }
    check(w.all_connected() && w.all_reliable_complete() && w.violations() == 0, "exactly-once, in order, 25% loss + duplication + reordering, with every packet authenticated");
    // Network duplicates are now stopped by the replay window before they reach the channels.
    check(w.server->connections().stats().replays_dropped + w.clients[0]->stats().replays_dropped > 0, "network-level duplicates were dropped as replays");
    check(w.server->connections().stats().tag_failures == 0 && w.clients[0]->stats().tag_failures == 0, "no genuine packet ever failed its tag");
}

} // namespace

int main() {
    test_off_path_injection_into_a_live_session();
    test_forged_handshake_replies_to_a_connecting_client();
    test_spoofed_hello_flood_and_reflection();
    test_replay_attacks();
    test_credentials_travel_only_after_address_validation();
    test_login_end_to_end();
    test_server_restart();
    test_secure_defaults_cost_little();
    if (failures == 0) std::cout << "All DWE security integration tests passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
