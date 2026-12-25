#pragma once

#include "dwe/core/Crypto.h"
#include "dwe/core/Packet.h"
#include "dwe/core/ReplayWindow.h"
#include "dwe/network/Authenticator.h"
#include "dwe/network/ChannelManager.h"
#include "dwe/network/Endpoint.h"
#include "dwe/network/RateLimiter.h"
#include "dwe/network/Time.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dwe::network {

// Admission control has two tiers, because the source address of a datagram can be forged until the sender
// has proven otherwise:
//
//  * BEFORE authentication nothing is keyed by the claimed address in a table that can fill up. Datagrams from
//    unknown endpoints are accepted only if they are a Hello; Hello is limited per endpoint in a FIXED-SIZE
//    salted hash table (hello_per_endpoint / hello_slots) and globally (challenge_global). A datagram for an
//    established session consumes only the global verification budget (verify_global, a CPU guard); a forger
//    naming a victim's address therefore cannot use up the victim's own budget.
//  * AFTER the tag has verified, per-session buckets (session_packets / session_bytes) limit what a
//    genuine client may send, and per-endpoint tables are used only for endpoints that already passed the cookie.
struct RateLimitConfig {
    TokenBucketConfig session_packets{200.0, 400.0, true};              // per session, after tag verification
    TokenBucketConfig session_bytes{256.0 * 1024, 512.0 * 1024, true};  // per session (burst >= 1200)
    TokenBucketConfig verify_global{500000.0, 1000000.0, true};         // tag verifications per second, whole server
    TokenBucketConfig hello_per_endpoint{4.0, 8.0, true};               // Hello per endpoint, fixed-size hashed table
    std::size_t hello_slots = 65536;
    TokenBucketConfig hello_global{1000.0, 2000.0, true};               // new sessions per second, whole server
    TokenBucketConfig challenge_global{100000.0, 200000.0, true};       // cookies computed per second (CPU guard)
    TokenBucketConfig auth_attempts_per_endpoint{0.5, 5.0, true};       // login attempts, cookie-verified endpoints only
    std::size_t max_tracked_endpoints = 65536;                          // bound for that table (verified addresses only)

    static RateLimitConfig unlimited() {
        RateLimitConfig c;
        c.session_packets = c.session_bytes = c.verify_global = c.hello_per_endpoint = TokenBucketConfig::unlimited();
        c.hello_global = c.challenge_global = c.auth_attempts_per_endpoint = TokenBucketConfig::unlimited();
        return c;
    }
};

enum class DuplicateLoginPolicy {
    KickExisting,  // the newest login wins; the old session gets Disconnect(Replaced)
    RejectNew      // the old session stays; the new login is rejected (AlreadyLoggedIn)
};

struct SecurityConfig {
    // Who is allowed in. Null means everybody is accepted as an anonymous guest (player_id 0).
    std::shared_ptr<IAuthenticator> authenticator;
    // A handshake cookie is valid for the interval it was issued in and the one after it.
    std::chrono::seconds cookie_interval{10};
    // The cookie secret is replaced this often; the previous one is kept for one cookie lifetime so that
    // cookies issued just before a rotation stay valid.
    std::chrono::seconds cookie_secret_lifetime{600};
    std::size_t max_pending_auth = 1024;                            // logins waiting for an asynchronous backend
    std::chrono::milliseconds auth_timeout = std::chrono::seconds(5);
    DuplicateLoginPolicy duplicate_login = DuplicateLoginPolicy::KickExisting;
    // Source of the cookie secret and the session keys. Default: operating-system entropy.
    // Tests and the simulator inject a deterministic source (NOT secure).
    dwe::core::RandomFn random;
};

struct ConnectionConfig {
    std::size_t max_sessions = 128;
    std::chrono::milliseconds idle_timeout = std::chrono::seconds(15);
    ChannelConfig channel;
    RateLimitConfig rate;
    SecurityConfig security;
    std::chrono::milliseconds timer_interval = std::chrono::milliseconds(5);     // retransmission timer scan
    std::chrono::milliseconds expire_interval = std::chrono::milliseconds(250);  // idle-session sweep
};

struct ConnectionResult {
    bool accepted{false};
    bool session_created{false};
    bool disconnected{false};
    bool rate_limited{false};
    bool challenged{false};     // the sender was asked to prove its address (Challenge sent)
    bool auth_pending{false};   // login accepted for processing; the answer will come from update()
    dwe::core::SessionId session_id{0};   // set when a session was created
    PlayerId player_id{0};
    std::optional<dwe::core::Packet> response;               // direct reply to the sender, if any
    std::vector<dwe::core::ChannelMessage> delivered;        // application messages ready for the game
    std::string error;                                       // why a packet was dropped (diagnostics only)
};

// A packet the manager wants sent that is not a direct reply (acks, retransmissions, ...).
struct OutgoingPacket {
    NetworkEndpoint endpoint;
    dwe::core::Packet packet;
};

struct ConnectedSession {
    dwe::core::SessionId session_id{0};
    PlayerId player_id{0};
    NetworkEndpoint endpoint;
};

struct ManagerStats {
    std::uint64_t sessions_created = 0;
    std::uint64_t sessions_replaced = 0;   // same endpoint, new client incarnation (different nonce)
    std::uint64_t sessions_closed = 0;     // by Disconnect
    std::uint64_t sessions_expired = 0;    // idle
    std::uint64_t sessions_failed = 0;     // reliable delivery exhausted its retransmissions
    std::uint64_t rejected_full = 0;
    // admission (before authentication)
    std::uint64_t dropped_malformed = 0;      // not a DWEP datagram (size, magic, version)
    std::uint64_t dropped_unsolicited = 0;    // from an endpoint without a session and not a Hello
    std::uint64_t hello_endpoint_limited = 0; // Hello over the per-endpoint limit (fixed-size hashed table)
    std::uint64_t verification_shed = 0;      // session packets dropped unverified: global verification budget spent
    std::uint64_t session_rate_limited = 0;   // authenticated packets over the per-session limit
    std::uint64_t rate_limited_hellos = 0;
    std::uint64_t rng_failures = 0;           // the system random source failed (no key was created)
    std::uint64_t cookie_secret_rotations = 0;
    std::uint64_t rate_limited_auth = 0;
    std::uint64_t packets_processed = 0;
    // handshake / address validation
    std::uint64_t challenges_sent = 0;
    std::uint64_t cookie_failures = 0;        // Hello carried a cookie that did not validate
    std::uint64_t challenge_rate_limited = 0;
    // authentication
    std::uint64_t auth_accepted = 0;
    std::uint64_t auth_rejected = 0;
    std::uint64_t auth_unavailable = 0;
    std::uint64_t auth_timeouts = 0;
    std::uint64_t duplicate_logins_replaced = 0;
    std::uint64_t duplicate_logins_rejected = 0;
    // per-packet authentication
    std::uint64_t unknown_session_packets = 0;
    std::uint64_t tag_failures = 0;           // forged or corrupted: wrong session key
    std::uint64_t replays_dropped = 0;        // valid tag, packet number seen before (or too old)
};

// Session table plus everything bound to a session: keys, identity, channels (reliability), rate limits, liveness.
//
// Typical server loop:
//   if (!manager.admit(endpoint, datagram_size, now)) drop;          // rate limit, before parsing
//   result = manager.process(packet, endpoint, now);                  // send result.response; use result.delivered
//   manager.update(now);                                              // timers, acks, retransmissions, async logins
//   for (auto& out : manager.take_outgoing()) send(out);
//
// Security properties (see docs/architecture/security.md):
//  * No state is allocated and no answer larger than the request is sent until the sender has proven
//    that it receives traffic at its claimed address (handshake cookie).
//  * Every session-phase packet carries a tag and a packet number; forged packets and replays are
//    dropped silently and never refresh a session's liveness.
class ConnectionManager {
public:
    using Clock = dwe::network::Clock;
    using TimePoint = dwe::network::TimePoint;

    explicit ConnectionManager(ConnectionConfig config);
    explicit ConnectionManager(std::size_t max_sessions = 128,
                               std::chrono::milliseconds idle_timeout = std::chrono::seconds(15));

    // First look at a raw datagram, before it is deserialized. Everything but Process means: drop it
    // silently (no reply, so a flooder or a spoofed victim gets nothing back). Allocates no per-sender state.
    enum class Admission { Process, DropMalformed, DropUnsolicited, DropHelloLimited, DropVerificationShed };
    Admission admit_datagram(const NetworkEndpoint& endpoint, std::span<const std::uint8_t> datagram, TimePoint now);

    ConnectionResult process(const dwe::core::Packet& packet, const NetworkEndpoint& endpoint,
                             TimePoint now = Clock::now());

    // Application -> session. Reliable messages are queued; the next update() transmits them.
    SendStatus send(dwe::core::SessionId session_id, dwe::core::ChannelId channel,
                    std::span<const std::uint8_t> data, TimePoint now = Clock::now());

    // Drives time-based work: flushes acks/transmissions for sessions with news, runs the
    // retransmission timers, polls asynchronous logins, fails dead sessions, sweeps idle sessions.
    void update(TimePoint now = Clock::now());
    std::vector<OutgoingPacket> take_outgoing();
    // Sessions created since the last call (synchronous and asynchronous logins alike).
    std::vector<ConnectedSession> take_connected();

    // Closes every session, notifying each peer (ServerShutdown) via take_outgoing().
    void close_all(dwe::core::DisconnectReason reason);

    std::size_t expire(TimePoint now = Clock::now());
    std::size_t active_sessions() const noexcept;
    std::size_t pending_logins() const noexcept { return pending_.size(); }
    bool has_session(dwe::core::SessionId session_id) const noexcept;
    std::optional<NetworkEndpoint> endpoint_of(dwe::core::SessionId session_id) const;
    std::optional<PlayerId> player_of(dwe::core::SessionId session_id) const;
    std::optional<dwe::core::SessionId> session_of_player(PlayerId player_id) const;
    std::optional<ChannelStats> channel_stats(dwe::core::SessionId session_id) const;
    std::optional<Duration> rtt_of(dwe::core::SessionId session_id) const;

    const ManagerStats& stats() const noexcept { return stats_; }
    // Summed over all sessions, including those that have already ended (their counters are kept).
    ChannelStats aggregate_channel_stats() const;
    // Endpoints with limiter state: only addresses that passed the cookie check ever get an entry.
    std::size_t tracked_endpoints() const noexcept { return auth_attempt_limiter_.tracked(); }

private:
    struct Session {
        Session(dwe::core::SessionId session_id, NetworkEndpoint ep, std::string ep_key, std::uint64_t nonce,
                PlayerId player, const std::array<std::uint8_t, dwe::core::kSessionKeySize>& key_material,
                TimePoint now, const ChannelConfig& channel_config, const RateLimitConfig& rate)
            : id(session_id), endpoint(std::move(ep)), key(std::move(ep_key)), client_nonce(nonce), player_id(player),
              session_key(key_material), keys(dwe::core::derive_session_keys(key_material, /*is_client=*/false)),
              last_seen(now), channels(session_id, channel_config),
              packet_bucket(rate.session_packets, now), byte_bucket(rate.session_bytes, now) {}
        ~Session() { dwe::core::secure_zero(session_key.data(), session_key.size()); }
        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;

        dwe::core::SessionId id;
        NetworkEndpoint endpoint;
        std::string key;
        std::uint64_t client_nonce;
        PlayerId player_id;
        std::array<std::uint8_t, dwe::core::kSessionKeySize> session_key;  // kept to answer a retransmitted Hello
        dwe::core::SessionKeys keys;
        std::uint64_t send_packet_number{1};
        dwe::core::ReplayWindow replay;
        TimePoint last_seen;
        ChannelManager channels;
        TokenBucket packet_bucket;   // limits what an authenticated client may send
        TokenBucket byte_bucket;
        bool dirty{false};
    };

    struct PendingLogin {
        NetworkEndpoint endpoint;
        std::string key;
        std::uint64_t nonce;
        AuthTicket ticket;
        TimePoint started;
        std::uint32_t hello_sequence;
    };

    ConnectionResult handle_hello(const dwe::core::Packet& packet, const NetworkEndpoint& endpoint,
                                  const std::string& key, TimePoint now);
    ConnectionResult handle_session_packet(dwe::core::Packet packet, const NetworkEndpoint& endpoint, TimePoint now);
    // Creates the session (or refuses it) once a login has been accepted. Used for synchronous and asynchronous logins.
    ConnectionResult finish_login(const NetworkEndpoint& endpoint, const std::string& key, std::uint64_t nonce,
                                  std::uint32_t hello_sequence, const AuthIdentity& identity, TimePoint now);

    dwe::core::Packet make_reject(std::uint64_t nonce, std::uint32_t sequence, dwe::core::RejectReason reason);
    dwe::core::Packet make_welcome(const Session& session, std::uint64_t nonce, std::uint32_t sequence);
    ConnectionResult reject_result(std::uint64_t nonce, std::uint32_t sequence, dwe::core::RejectReason reason, std::string why);

    std::uint64_t cookie_epoch(TimePoint now) const;
    std::array<std::uint8_t, dwe::core::kCookieSize> compute_cookie(const dwe::core::HmacSha256& key, const std::string& endpoint_key,
                                                                    std::uint64_t nonce, std::uint64_t epoch) const;
    void maybe_rotate_cookie_secret(TimePoint now);
    void init_global_buckets(TimePoint now);
    bool cookie_valid(const std::vector<std::uint8_t>& cookie, const std::string& endpoint_key, std::uint64_t nonce,
                      TimePoint now) const;

    // Looks a session up and checks endpoint and idleness; nullptr when it must be treated as unknown.
    Session* find_valid(dwe::core::SessionId id, const NetworkEndpoint& endpoint, TimePoint now);
    void seal_for(Session& session, dwe::core::Packet& packet);
    void mark_dirty(Session& session);
    void service(Session& session, TimePoint now, std::vector<dwe::core::SessionId>& failed);
    void queue_disconnect(Session& session, dwe::core::DisconnectReason reason);
    void remove_session(dwe::core::SessionId session_id);
    void process_pending_logins(TimePoint now);
    dwe::core::SessionId allocate_session_id();
    static std::string endpoint_key(const NetworkEndpoint& endpoint);

    ConnectionConfig config_;
    dwe::core::RandomFn random_;
    std::shared_ptr<IAuthenticator> authenticator_;
    dwe::core::HmacSha256 cookie_key_;            // signs new cookies
    dwe::core::HmacSha256 previous_cookie_key_;   // still accepted for one cookie lifetime after a rotation
    bool has_previous_cookie_key_{false};
    TimePoint cookie_key_since_{};
    bool cookie_key_clock_started_{false};
    dwe::core::SessionId next_session_id_{1};
    AuthTicket next_ticket_{1};
    std::unordered_map<dwe::core::SessionId, Session> sessions_;
    std::unordered_map<std::string, dwe::core::SessionId> endpoint_to_session_;
    std::unordered_map<PlayerId, dwe::core::SessionId> player_to_session_;
    std::unordered_map<std::string, PendingLogin> pending_;
    std::vector<dwe::core::SessionId> dirty_;
    std::vector<OutgoingPacket> outgoing_;
    std::vector<ConnectedSession> connected_;
    ChannelStats retired_stats_;  // counters of sessions that no longer exist

    HashedRateLimiter hello_limiter_;             // unauthenticated senders: fixed size, salted
    EndpointRateLimiter auth_attempt_limiter_;    // cookie-verified endpoints only
    TokenBucket hello_global_;
    TokenBucket challenge_global_;
    TokenBucket verify_global_;
    bool global_buckets_ready_{false};
    std::string key_buffer_;                      // scratch for endpoint keys on the admission path

    TimePoint last_timer_scan_{};
    TimePoint last_expire_{};
    TimePoint last_prune_{};
    bool timer_scanned_{false};
    bool expired_once_{false};
    bool pruned_once_{false};
    ManagerStats stats_;
};

} // namespace dwe::network
