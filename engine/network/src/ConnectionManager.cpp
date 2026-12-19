#include "dwe/network/ConnectionManager.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace dwe::network {

using namespace dwe::core;

namespace {
// Fresh key material that is wiped when it goes out of scope.
struct Secret32 {
    std::array<std::uint8_t, 32> bytes{};
    ~Secret32() { secure_zero(bytes.data(), bytes.size()); }
    std::span<const std::uint8_t> span() const { return std::span<const std::uint8_t>(bytes); }
};
// A start-up secret must never be weak: if the system has no secure randomness the server refuses to run.
Secret32 draw_secret(const RandomFn& random) {
    Secret32 secret;
    if (!random(secret.bytes.data(), secret.bytes.size())) {
        throw std::runtime_error("DWE: no secure random source available; refusing to start");
    }
    return secret;
}
} // namespace

ConnectionManager::ConnectionManager(ConnectionConfig config)
    : config_(std::move(config)),
      random_(config_.security.random ? config_.security.random : default_random()),
      authenticator_(config_.security.authenticator ? config_.security.authenticator
                                                    : std::make_shared<AnonymousAuthenticator>()),
      hello_limiter_(config_.rate.hello_per_endpoint, config_.rate.hello_slots, draw_secret(random_).span()),
      auth_attempt_limiter_(config_.rate.auth_attempts_per_endpoint, config_.rate.max_tracked_endpoints) {
    if (config_.idle_timeout <= std::chrono::milliseconds::zero()) config_.idle_timeout = std::chrono::seconds(15);
    if (config_.security.cookie_interval <= std::chrono::seconds::zero()) config_.security.cookie_interval = std::chrono::seconds(10);
    // The cookie secret never leaves this object; a restart invalidates every outstanding cookie.
    cookie_key_.set_key(draw_secret(random_).span());
}

ConnectionManager::ConnectionManager(std::size_t max_sessions, std::chrono::milliseconds idle_timeout)
    : ConnectionManager([&] {
          ConnectionConfig c;
          c.max_sessions = max_sessions;
          c.idle_timeout = idle_timeout;
          return c;
      }()) {}

std::string ConnectionManager::endpoint_key(const NetworkEndpoint& endpoint) {
    return endpoint.address + ":" + std::to_string(endpoint.port);
}

SessionId ConnectionManager::allocate_session_id() {
    // IDs are unique within this process lifetime, but intentionally are not authentication tokens.
    for (;;) {
        const auto candidate = next_session_id_++;
        if (next_session_id_ == 0) next_session_id_ = 1;
        if (candidate != 0 && sessions_.find(candidate) == sessions_.end()) return candidate;
    }
}

void ConnectionManager::remove_session(SessionId session_id) {
    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) return;
    retired_stats_ += it->second.channels.stats();
    endpoint_to_session_.erase(it->second.key);
    if (it->second.player_id != 0) {
        const auto player = player_to_session_.find(it->second.player_id);
        if (player != player_to_session_.end() && player->second == session_id) player_to_session_.erase(player);
    }
    sessions_.erase(it);
}

void ConnectionManager::mark_dirty(Session& session) {
    if (session.dirty) return;
    session.dirty = true;
    dirty_.push_back(session.id);
}

void ConnectionManager::seal_for(Session& session, Packet& packet) {
    seal_packet(packet, session.keys.send, session.send_packet_number++);
}

void ConnectionManager::queue_disconnect(Session& session, DisconnectReason reason) {
    Packet packet;
    packet.type = MessageType::Disconnect;
    packet.sequence = 0;
    if (!encode_disconnect_payload(DisconnectMessage{session.id, reason}, packet.payload)) return;
    seal_for(session, packet);
    outgoing_.push_back({session.endpoint, std::move(packet)});
}

// ------------------------------------------------------------------------------------------ cookies

std::uint64_t ConnectionManager::cookie_epoch(TimePoint now) const {
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    const auto interval = std::max<std::int64_t>(1, config_.security.cookie_interval.count());
    return static_cast<std::uint64_t>(seconds / interval);
}

std::array<std::uint8_t, kCookieSize> ConnectionManager::compute_cookie(const HmacSha256& key, const std::string& endpoint_key,
                                                                        std::uint64_t nonce, std::uint64_t epoch) const {
    // cookie = HMAC(server secret, label | epoch | client nonce | claimed endpoint)[0..16]
    // It is bound to the address the Hello came from, so only a party that receives packets sent to that
    // address can ever present it.
    static const char kLabel[] = "DWE cookie v3";
    std::uint8_t fixed[16];
    for (int i = 0; i < 8; ++i) fixed[i] = static_cast<std::uint8_t>(epoch >> (56 - 8 * i));
    for (int i = 0; i < 8; ++i) fixed[8 + i] = static_cast<std::uint8_t>(nonce >> (56 - 8 * i));
    const Digest256 tag = key.compute(
        {std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(kLabel), sizeof(kLabel) - 1),
         std::span<const std::uint8_t>(fixed, sizeof(fixed)),
         std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(endpoint_key.data()), endpoint_key.size())});
    std::array<std::uint8_t, kCookieSize> cookie;
    std::copy(tag.begin(), tag.begin() + static_cast<std::ptrdiff_t>(kCookieSize), cookie.begin());
    return cookie;
}

bool ConnectionManager::cookie_valid(const std::vector<std::uint8_t>& cookie, const std::string& endpoint_key,
                                     std::uint64_t nonce, TimePoint now) const {
    if (cookie.size() != kCookieSize) return false;
    const std::uint64_t epoch = cookie_epoch(now);
    bool match = false;
    // Evaluate every candidate unconditionally so the timing does not reveal which one matched.
    const auto check = [&](const HmacSha256& key) {
        for (const std::uint64_t e : {epoch, epoch == 0 ? std::uint64_t{0} : epoch - 1}) {
            const auto expected = compute_cookie(key, endpoint_key, nonce, e);
            match = constant_time_equal(cookie.data(), expected.data(), kCookieSize) || match;
        }
    };
    check(cookie_key_);
    // Cookies signed with the previous secret stay acceptable until they would have expired anyway.
    if (has_previous_cookie_key_ && now - cookie_key_since_ < 2 * config_.security.cookie_interval) check(previous_cookie_key_);
    return match;
}

void ConnectionManager::maybe_rotate_cookie_secret(TimePoint now) {
    if (!cookie_key_clock_started_) {
        cookie_key_clock_started_ = true;
        cookie_key_since_ = now;
        return;
    }
    if (now - cookie_key_since_ < config_.security.cookie_secret_lifetime) return;
    Secret32 fresh;
    if (!random_(fresh.bytes.data(), fresh.bytes.size())) {
        // Never replace a good secret with a weak one: keep serving with the current key and try again shortly.
        ++stats_.rng_failures;
        cookie_key_since_ = now - config_.security.cookie_secret_lifetime + std::chrono::seconds(5);
        return;
    }
    previous_cookie_key_ = cookie_key_;
    has_previous_cookie_key_ = true;
    cookie_key_.set_key(fresh.span());
    cookie_key_since_ = now;
    ++stats_.cookie_secret_rotations;
}

void ConnectionManager::init_global_buckets(TimePoint now) {
    if (global_buckets_ready_) return;
    hello_global_ = TokenBucket(config_.rate.hello_global, now);
    challenge_global_ = TokenBucket(config_.rate.challenge_global, now);
    verify_global_ = TokenBucket(config_.rate.verify_global, now);
    global_buckets_ready_ = true;
}

// ------------------------------------------------------------------------------------------ admission

ConnectionManager::Admission ConnectionManager::admit_datagram(const NetworkEndpoint& endpoint,
                                                               std::span<const std::uint8_t> datagram, TimePoint now) {
    // 1. Is this a DWEP datagram at all? (deserialize() repeats and completes these checks.)
    static constexpr std::uint8_t kMagicBytes[4] = {'D', 'W', 'E', '1'};
    if (datagram.size() < kHeaderSize || std::memcmp(datagram.data(), kMagicBytes, sizeof(kMagicBytes)) != 0 ||
        datagram[4] != kProtocolVersion) {
        ++stats_.dropped_malformed;
        return Admission::DropMalformed;
    }
    init_global_buckets(now);
    const std::uint8_t type = datagram[5];
    key_buffer_.assign(endpoint.address);
    key_buffer_.push_back(':');
    key_buffer_.append(std::to_string(endpoint.port));

    // 2. A Hello may come from anyone. Its per-endpoint limit lives in a fixed-size salted table, so forging
    //    many source addresses cannot fill anything up or push a real client out.
    if (type == static_cast<std::uint8_t>(MessageType::Hello)) {
        if (!hello_limiter_.allow(key_buffer_, now)) {
            ++stats_.hello_endpoint_limited;
            return Admission::DropHelloLimited;
        }
        return Admission::Process;
    }
    // 3. Session traffic is only meaningful from the endpoint that owns the session. It is not limited per
    //    endpoint here (a forger could exhaust the real owner's budget); it draws on the global verification
    //    budget, which only bounds the CPU spent on tag checks, and is limited per session after the tag verifies.
    if (carries_trailer(static_cast<MessageType>(type)) && endpoint_to_session_.find(key_buffer_) != endpoint_to_session_.end()) {
        if (!verify_global_.try_consume(1.0, now)) {
            ++stats_.verification_shed;
            return Admission::DropVerificationShed;
        }
        return Admission::Process;
    }
    // 4. Everything else from an unknown endpoint is useless and costs nothing: no state, no reply.
    ++stats_.dropped_unsolicited;
    return Admission::DropUnsolicited;
}

ConnectionManager::Session* ConnectionManager::find_valid(SessionId id, const NetworkEndpoint& endpoint,
                                                          TimePoint now) {
    const auto it = sessions_.find(id);
    if (it == sessions_.end() || !(it->second.endpoint == endpoint)) return nullptr;
    // Idle sessions are dead even if the periodic sweep has not reached them yet.
    if (now - it->second.last_seen >= config_.idle_timeout) {
        remove_session(id);
        ++stats_.sessions_expired;
        return nullptr;
    }
    return &it->second;
}

// ------------------------------------------------------------------------------------------ messages

Packet ConnectionManager::make_reject(std::uint64_t nonce, std::uint32_t sequence, RejectReason reason) {
    Packet packet;
    packet.type = MessageType::Reject;
    packet.sequence = sequence;
    encode_reject_payload(RejectMessage{nonce, reason}, packet.payload);
    return packet;
}

Packet ConnectionManager::make_welcome(const Session& session, std::uint64_t nonce, std::uint32_t sequence) {
    Packet packet;
    packet.type = MessageType::Welcome;
    packet.sequence = sequence;
    WelcomeMessage welcome;
    welcome.nonce = nonce;
    welcome.session_id = session.id;
    welcome.session_key = session.session_key;
    welcome.player_id = session.player_id;
    encode_welcome_payload(welcome, packet.payload);
    return packet;
}

ConnectionResult ConnectionManager::reject_result(std::uint64_t nonce, std::uint32_t sequence, RejectReason reason,
                                                  std::string why) {
    ConnectionResult result;
    result.response = make_reject(nonce, sequence, reason);
    result.error = std::move(why);
    return result;
}

// ------------------------------------------------------------------------------------------- process

ConnectionResult ConnectionManager::process(const Packet& packet, const NetworkEndpoint& endpoint, TimePoint now) {
    ++stats_.packets_processed;
    ConnectionResult ignored;
    if (endpoint.address.empty() || endpoint.port == 0) {
        ignored.error = "invalid remote endpoint";
        return ignored;
    }
    switch (packet.type) {
        case MessageType::Hello:
            return handle_hello(packet, endpoint, endpoint_key(endpoint), now);
        case MessageType::Ping:
        case MessageType::Disconnect:
        case MessageType::ChannelData:
        case MessageType::Ack:
            return handle_session_packet(packet, endpoint, now);
        case MessageType::Echo:
        case MessageType::Error:
        case MessageType::Welcome:
        case MessageType::DisconnectAck:
        case MessageType::Challenge:
        case MessageType::Reject:
            // Reply-class messages are never answered, so two peers can never bounce packets forever.
            ignored.error = "unexpected reply-type message ignored";
            return ignored;
    }
    ignored.error = "message type is not supported by the connection manager";
    return ignored;
}

ConnectionResult ConnectionManager::handle_session_packet(Packet packet, const NetworkEndpoint& endpoint, TimePoint now) {
    ConnectionResult result;
    // Every session-phase payload starts with the session ID (readable before verification, which is
    // needed to find the key) and ends with the trailer.
    SessionId id = 0;
    const std::size_t wire_size = kHeaderSize + packet.payload.size();
    if (packet.payload.size() < kSessionIdSize + kTrailerSize ||
        !decode_session_id(std::span<const std::uint8_t>(packet.payload.data(), kSessionIdSize), id)) {
        result.error = "malformed session packet";
        return result;  // never answered: the sender is not authenticated
    }
    // Cheap checks first (endpoint, idleness), the HMAC only for a plausible sender.
    Session* session = find_valid(id, endpoint, now);
    if (!session) {
        ++stats_.unknown_session_packets;
        result.error = "unknown session or endpoint mismatch";
        return result;
    }
    std::uint64_t packet_number = 0;
    if (!open_packet(packet, session->keys.receive, packet_number)) {
        ++stats_.tag_failures;
        result.error = "authentication tag mismatch";
        return result;
    }
    // The tag verified: this really is the session's client, so its own budget applies (a forger cannot spend it).
    if (!session->packet_bucket.try_consume(1.0, now) ||
        !session->byte_bucket.try_consume(static_cast<double>(wire_size), now)) {
        ++stats_.session_rate_limited;
        result.rate_limited = true;
        result.error = "session rate limit exceeded";
        return result;
    }
    // Only after the tag is verified may the packet number touch the replay window.
    if (session->replay.check_and_mark(packet_number) != ReplayWindow::Result::Accepted) {
        ++stats_.replays_dropped;
        result.error = "replayed or too old packet";
        return result;
    }
    session->last_seen = now;  // liveness is refreshed by authenticated, fresh packets only
    session->channels.note_peer_activity(now);

    switch (packet.type) {
        case MessageType::ChannelData: {
            ChannelMessage message;
            if (!decode_channel_payload(packet.payload, message, &result.error)) return result;
            session->channels.on_channel_data(message.channel, packet.sequence, message.data, now);
            session->channels.drain_delivered(result.delivered);
            mark_dirty(*session);  // acknowledgement due
            result.accepted = true;
            return result;
        }
        case MessageType::Ack: {
            AckMessage ack;
            if (!decode_ack_payload(packet.payload, ack, &result.error)) return result;
            session->channels.on_ack(ack, now);
            mark_dirty(*session);  // window may have opened: send queued messages
            result.accepted = true;
            return result;
        }
        case MessageType::Ping: {
            Packet echo;
            echo.type = MessageType::Echo;
            echo.sequence = packet.sequence;
            echo.payload = packet.payload;
            seal_for(*session, echo);
            result.response = std::move(echo);
            result.accepted = true;
            return result;
        }
        case MessageType::Disconnect: {
            DisconnectMessage message;
            if (!decode_disconnect_payload(packet.payload, message, &result.error)) return result;
            Packet confirm;
            confirm.type = MessageType::DisconnectAck;
            confirm.sequence = packet.sequence;
            encode_session_id(session->id, confirm.payload);
            seal_for(*session, confirm);  // must happen before the keys are gone
            result.response = std::move(confirm);
            remove_session(session->id);
            ++stats_.sessions_closed;
            result.disconnected = true;
            result.accepted = true;
            return result;
        }
        default:
            result.error = "unexpected message type in a session";
            return result;
    }
}

ConnectionResult ConnectionManager::handle_hello(const Packet& packet, const NetworkEndpoint& endpoint,
                                                 const std::string& key, TimePoint now) {
    ConnectionResult result;
    HelloMessage hello;
    if (!decode_hello_payload(packet.payload, hello, &result.error)) return result;  // silent: nothing is sent to a malformed Hello

    // Per-endpoint Hello limits were applied at admission (fixed-size table); here only the global budgets.
    init_global_buckets(now);
    maybe_rotate_cookie_secret(now);

    // ---- Step 1: prove the address. Nothing below this block runs for a sender that has not shown a valid cookie.
    if (!cookie_valid(hello.cookie, key, hello.nonce, now)) {
        if (!hello.cookie.empty()) ++stats_.cookie_failures;
        if (!challenge_global_.try_consume(1.0, now)) {
            ++stats_.challenge_rate_limited;
            result.rate_limited = true;
            result.error = "global challenge rate limit exceeded";
            return result;
        }
        ChallengeMessage challenge;
        challenge.nonce = hello.nonce;
        challenge.cookie = compute_cookie(cookie_key_, key, hello.nonce, cookie_epoch(now));
        Packet reply;
        reply.type = MessageType::Challenge;
        reply.sequence = packet.sequence;
        encode_challenge_payload(challenge, reply.payload);  // 24 bytes: always smaller than the 64-byte-minimum Hello
        result.response = std::move(reply);
        result.challenged = true;
        ++stats_.challenges_sent;
        return result;
    }

    // ---- Step 2: the address is real. A Hello retransmission for an existing session is answered idempotently.
    const auto existing = endpoint_to_session_.find(key);
    bool replacing = false;
    if (existing != endpoint_to_session_.end()) {
        const auto it = sessions_.find(existing->second);
        if (it == sessions_.end()) {
            endpoint_to_session_.erase(existing);
        } else if (it->second.client_nonce == hello.nonce && now - it->second.last_seen < config_.idle_timeout) {
            result.response = make_welcome(it->second, hello.nonce, packet.sequence);
            result.accepted = true;
            return result;  // last_seen is NOT refreshed: only authenticated session packets keep a session alive
        } else {
            replacing = true;  // a different nonce (client restarted) or an expired session
        }
    }

    // A login for this endpoint is already being processed: this is a retransmission, ignore it.
    const auto pending = pending_.find(key);
    if (pending != pending_.end()) {
        if (pending->second.nonce == hello.nonce) {
            result.auth_pending = true;
            return result;
        }
        authenticator_->cancel(pending->second.ticket);  // the client restarted: drop its previous attempt
        pending_.erase(pending);
    }

    if (sessions_.size() + pending_.size() >= config_.max_sessions && !replacing) {
        if (!expired_once_ || now - last_expire_ >= std::chrono::milliseconds(50)) expire(now);
    }
    if (sessions_.size() + pending_.size() >= config_.max_sessions && !replacing) {
        ++stats_.rejected_full;
        return reject_result(hello.nonce, packet.sequence, RejectReason::ServerFull, "server is full");
    }
    if (pending_.size() >= config_.security.max_pending_auth) {
        ++stats_.rejected_full;
        return reject_result(hello.nonce, packet.sequence, RejectReason::ServerFull, "too many logins in progress");
    }
    if (!hello_global_.try_consume(1.0, now)) {
        ++stats_.rate_limited_hellos;
        result.rate_limited = true;
        result.error = "global session-creation rate limit exceeded";
        return result;
    }
    if (!auth_attempt_limiter_.allow(key, 1.0, now)) {
        ++stats_.rate_limited_auth;
        result.rate_limited = true;
        result.error = "too many login attempts from this endpoint";
        return result;
    }

    // ---- Step 3: authentication.
    const AuthTicket ticket = next_ticket_++;
    const AuthRequest request{endpoint, hello.nonce, std::span<const std::uint8_t>(hello.credentials)};
    const AuthResult auth = authenticator_->begin(ticket, request, now);
    switch (auth.status) {
        case AuthStatus::Accepted:
            return finish_login(endpoint, key, hello.nonce, packet.sequence, auth.identity, now);
        case AuthStatus::Pending:
            pending_[key] = PendingLogin{endpoint, key, hello.nonce, ticket, now, packet.sequence};
            result.auth_pending = true;
            return result;
        case AuthStatus::Unavailable:
            ++stats_.auth_unavailable;
            return reject_result(hello.nonce, packet.sequence, RejectReason::AuthenticationUnavailable, "login backend unavailable");
        case AuthStatus::Rejected:
            break;
    }
    ++stats_.auth_rejected;
    return reject_result(hello.nonce, packet.sequence, RejectReason::AuthenticationFailed, "authentication failed");
}

ConnectionResult ConnectionManager::finish_login(const NetworkEndpoint& endpoint, const std::string& key,
                                                 std::uint64_t nonce, std::uint32_t hello_sequence,
                                                 const AuthIdentity& identity, TimePoint now) {
    // Draw the session key first: if the system has no secure randomness nothing else may change (nobody is kicked).
    std::array<std::uint8_t, kSessionKeySize> session_key;
    if (!random_(session_key.data(), session_key.size())) {
        secure_zero(session_key.data(), session_key.size());
        ++stats_.rng_failures;
        return reject_result(nonce, hello_sequence, RejectReason::AuthenticationUnavailable, "no secure random source");
    }
    // One session per player: the policy decides who wins when the same player logs in twice.
    if (identity.player_id != 0) {
        const auto owner = player_to_session_.find(identity.player_id);
        if (owner != player_to_session_.end()) {
            const auto old = sessions_.find(owner->second);
            if (old != sessions_.end() && old->second.key != key) {
                if (config_.security.duplicate_login == DuplicateLoginPolicy::RejectNew) {
                    ++stats_.duplicate_logins_rejected;
                    secure_zero(session_key.data(), session_key.size());
                    return reject_result(nonce, hello_sequence, RejectReason::AlreadyLoggedIn, "player already logged in");
                }
                queue_disconnect(old->second, DisconnectReason::Replaced);
                remove_session(old->second.id);
                ++stats_.duplicate_logins_replaced;
            }
        }
    }
    // The same endpoint starting over (new nonce): its old session and sequence state must not be reused.
    const auto same_endpoint = endpoint_to_session_.find(key);
    if (same_endpoint != endpoint_to_session_.end()) {
        const auto it = sessions_.find(same_endpoint->second);
        if (it != sessions_.end()) {
            if (it->second.client_nonce != nonce) ++stats_.sessions_replaced;
            else ++stats_.sessions_expired;
            remove_session(it->second.id);
        } else {
            endpoint_to_session_.erase(same_endpoint);
        }
    }
    if (sessions_.size() >= config_.max_sessions) {  // the table may have filled while an asynchronous login was pending
        ++stats_.rejected_full;
        secure_zero(session_key.data(), session_key.size());
        return reject_result(nonce, hello_sequence, RejectReason::ServerFull, "server is full");
    }

    const SessionId session_id = allocate_session_id();
    const auto inserted = sessions_.try_emplace(session_id, session_id, endpoint, key, nonce, identity.player_id,
                                                session_key, now, config_.channel, config_.rate);
    secure_zero(session_key.data(), session_key.size());
    endpoint_to_session_[key] = session_id;
    if (identity.player_id != 0) player_to_session_[identity.player_id] = session_id;
    ++stats_.sessions_created;
    ++stats_.auth_accepted;
    connected_.push_back(ConnectedSession{session_id, identity.player_id, endpoint});

    ConnectionResult result;
    result.response = make_welcome(inserted.first->second, nonce, hello_sequence);
    result.accepted = true;
    result.session_created = true;
    result.session_id = session_id;
    result.player_id = identity.player_id;
    return result;
}

void ConnectionManager::process_pending_logins(TimePoint now) {
    if (pending_.empty()) return;
    std::vector<std::string> keys;
    keys.reserve(pending_.size());
    for (const auto& entry : pending_) keys.push_back(entry.first);
    for (const auto& key : keys) {
        const auto it = pending_.find(key);
        if (it == pending_.end()) continue;
        const PendingLogin login = it->second;
        std::optional<AuthResult> answer = authenticator_->poll(login.ticket, now);
        if (!answer && now - login.started >= config_.security.auth_timeout) {
            authenticator_->cancel(login.ticket);
            ++stats_.auth_timeouts;
            answer = AuthResult{AuthStatus::Unavailable, {}};
        }
        if (!answer || answer->status == AuthStatus::Pending) continue;
        pending_.erase(key);
        ConnectionResult outcome;
        switch (answer->status) {
            case AuthStatus::Accepted:
                outcome = finish_login(login.endpoint, login.key, login.nonce, login.hello_sequence, answer->identity, now);
                break;
            case AuthStatus::Unavailable:
                ++stats_.auth_unavailable;
                outcome = reject_result(login.nonce, login.hello_sequence, RejectReason::AuthenticationUnavailable, "login backend unavailable");
                break;
            default:
                ++stats_.auth_rejected;
                outcome = reject_result(login.nonce, login.hello_sequence, RejectReason::AuthenticationFailed, "authentication failed");
                break;
        }
        if (outcome.response) outgoing_.push_back({login.endpoint, std::move(*outcome.response)});
    }
}

// ------------------------------------------------------------------------------------ application API

SendStatus ConnectionManager::send(SessionId session_id, ChannelId channel, std::span<const std::uint8_t> data,
                                   TimePoint now) {
    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) return SendStatus::UnknownSession;
    const auto status = it->second.channels.send(channel, data, now);
    if (status == SendStatus::Ok) mark_dirty(it->second);
    return status;
}

// ------------------------------------------------------------------------------------------- timers

void ConnectionManager::service(Session& session, TimePoint now, std::vector<SessionId>& failed) {
    session.channels.update(now);
    std::vector<Packet> packets;
    session.channels.drain_outgoing(packets);
    for (auto& p : packets) {
        seal_for(session, p);
        outgoing_.push_back({session.endpoint, std::move(p)});
    }
    if (session.channels.failed()) failed.push_back(session.id);
}

void ConnectionManager::update(TimePoint now) {
    std::vector<SessionId> failed;

    // 1. Sessions that just received something (ack due) or have new data to send: act immediately.
    for (const auto id : dirty_) {
        const auto it = sessions_.find(id);
        if (it == sessions_.end()) continue;
        it->second.dirty = false;
        service(it->second, now, failed);
    }
    dirty_.clear();

    // 2. Retransmission timers: scanning every session each call would cost O(sessions) per
    // packet, so the scan runs on a fixed interval instead.
    if (!timer_scanned_ || now - last_timer_scan_ >= config_.timer_interval) {
        timer_scanned_ = true;
        last_timer_scan_ = now;
        for (auto& entry : sessions_) service(entry.second, now, failed);
    }

    // 3. A session whose reliable channel ran out of retransmissions cannot be repaired: close it.
    for (const auto id : failed) {
        const auto it = sessions_.find(id);
        if (it == sessions_.end()) continue;
        queue_disconnect(it->second, DisconnectReason::Timeout);
        remove_session(id);
        ++stats_.sessions_failed;
    }

    // 4. Logins waiting for an asynchronous backend.
    process_pending_logins(now);

    // 5. Housekeeping.
    maybe_rotate_cookie_secret(now);
    if (!expired_once_ || now - last_expire_ >= config_.expire_interval) expire(now);
    if (!pruned_once_ || now - last_prune_ >= std::chrono::seconds(1)) {
        pruned_once_ = true;
        last_prune_ = now;
        auth_attempt_limiter_.prune(now);
    }
}

std::size_t ConnectionManager::expire(TimePoint now) {
    expired_once_ = true;
    last_expire_ = now;
    std::vector<SessionId> expired;
    for (const auto& entry : sessions_) {
        if (now - entry.second.last_seen >= config_.idle_timeout) expired.push_back(entry.first);
    }
    for (const auto id : expired) {
        queue_disconnect(sessions_.at(id), DisconnectReason::Timeout);  // best effort
        remove_session(id);
    }
    stats_.sessions_expired += expired.size();
    return expired.size();
}

std::vector<OutgoingPacket> ConnectionManager::take_outgoing() { return std::exchange(outgoing_, {}); }
std::vector<ConnectedSession> ConnectionManager::take_connected() { return std::exchange(connected_, {}); }

void ConnectionManager::close_all(DisconnectReason reason) {
    for (auto& entry : sessions_) {
        queue_disconnect(entry.second, reason);
        retired_stats_ += entry.second.channels.stats();
    }
    for (const auto& entry : pending_) authenticator_->cancel(entry.second.ticket);
    sessions_.clear();
    endpoint_to_session_.clear();
    player_to_session_.clear();
    pending_.clear();
    dirty_.clear();
}

// ------------------------------------------------------------------------------------------ queries

std::size_t ConnectionManager::active_sessions() const noexcept { return sessions_.size(); }

bool ConnectionManager::has_session(SessionId session_id) const noexcept {
    return sessions_.find(session_id) != sessions_.end();
}

std::optional<NetworkEndpoint> ConnectionManager::endpoint_of(SessionId session_id) const {
    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) return std::nullopt;
    return it->second.endpoint;
}

std::optional<PlayerId> ConnectionManager::player_of(SessionId session_id) const {
    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) return std::nullopt;
    return it->second.player_id;
}

std::optional<SessionId> ConnectionManager::session_of_player(PlayerId player_id) const {
    const auto it = player_to_session_.find(player_id);
    if (it == player_to_session_.end()) return std::nullopt;
    return it->second;
}

std::optional<ChannelStats> ConnectionManager::channel_stats(SessionId session_id) const {
    const auto it = sessions_.find(session_id);
    if (it == sessions_.end()) return std::nullopt;
    return it->second.channels.stats();
}

std::optional<Duration> ConnectionManager::rtt_of(SessionId session_id) const {
    const auto it = sessions_.find(session_id);
    if (it == sessions_.end() || !it->second.channels.rtt().has_sample()) return std::nullopt;
    return it->second.channels.rtt().srtt();
}

ChannelStats ConnectionManager::aggregate_channel_stats() const {
    ChannelStats total = retired_stats_;
    for (const auto& entry : sessions_) total += entry.second.channels.stats();
    return total;
}

} // namespace dwe::network
