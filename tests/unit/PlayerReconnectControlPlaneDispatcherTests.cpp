#include "dwe/world/PlayerReconnectControlPlaneDispatcher.h"

#include <atomic>
#include <iostream>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace dwe::world;

class TestPeers final : public IAuthenticatedServerTransport {
public:
    std::optional<AuthenticatedServerPeer> authenticated_peer(
        dwe::core::SessionId session) const override {
        const auto it = peers.find(session);
        return it == peers.end() ? std::nullopt
                                 : std::optional<AuthenticatedServerPeer>(it->second);
    }
    std::unordered_map<dwe::core::SessionId, AuthenticatedServerPeer> peers;
};

class TestCredentialVerifier final : public IPlayerReconnectCredentialVerifier {
public:
    std::function<void()> on_verify;
    PlayerReconnectCredentialStatus verify_signature(
        ServerID issuer, std::string_view key_id,
        std::span<const std::uint8_t> bytes,
        std::span<const std::uint8_t, 64> signature) const override {
        if (on_verify) on_verify();
        if (issuer != ServerID{44} || key_id != "issuer-key" || bytes.empty())
            return PlayerReconnectCredentialStatus::UnknownOrRevokedKey;
        for (const auto value : signature)
            if (value != 0xa5) return PlayerReconnectCredentialStatus::InvalidSignature;
        return PlayerReconnectCredentialStatus::Valid;
    }
};

class TestReconnectResolver final : public IPlayerReconnectResolver {
public:
    mutable std::function<PlayerReconnectPlan(dwe::network::PlayerId, ServerID)> on_resolve;
    PlayerReconnectPlan resolve(dwe::network::PlayerId player,
                                ServerID local_server) const override {
        if (on_resolve) return on_resolve(player, local_server);
        return {PlayerReconnectStatus::LocalAuthority, player, {20}, local_server, 1};
    }
};

static ServerControlFrame make_v2_frame(const PlayerReconnectControlMessage& request,
                                        bool valid_signature = true) {
    PlayerReconnectControlEnvelopeV2 envelope;
    envelope.message = request;
    envelope.credential.claims = {
        ServerID{44}, "issuer-key", request.player, request.target, request.requester,
        request.region, request.request_id, request.ownership_epoch, 1000, 1020
    };
    envelope.credential.signature.fill(valid_signature ? 0xa5 : 0x00);
    const auto wire = PlayerReconnectControlCodecV2::encode(envelope);
    return {ServerControlFrameKind::Reconnect,
            wire.value_or(std::vector<std::uint8_t>{})};
}

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    RegionAuthority authority;
    WorldRegionDirectory directory;
    check(directory.register_server({1}), "register first requester server");
    check(directory.register_server({2}), "register local owner server");
    check(directory.register_server({3}), "register second requester server");
    RegionMigrationCoordinator migration(authority, directory);
    check(migration.assign_region({20}, {2}), "assign region to local owner");
    RegionRoutingBootstrap bootstrap(migration);
    RegionRoutingAdmissionGate admission(bootstrap, migration);
    InMemoryPlayerRegionAssignmentStore assignments;
    check(assignments.assign(9001, {20}), "assign stable player identity");
    check(assignments.assign(9002, {20}), "assign second player for request-ID collision coverage");
    check(assignments.assign(9003, {20}), "assign player for second requester coverage");
    PlayerReconnectResolver resolver(assignments, bootstrap, migration, admission);
    bootstrap.start();
    while (bootstrap.status().state == RegionRoutingBootstrapState::Reconciling)
        bootstrap.advance();
    check(bootstrap.status().ready(), "complete routing bootstrap");

    TestPeers identities;
    identities.peers.emplace(77, AuthenticatedServerPeer{77, {1}});
    std::vector<std::pair<dwe::core::SessionId, ServerControlFrame>> outbound;
    std::mutex outbound_mutex;
    std::vector<PlayerReconnectControlMessage> queued;
    std::vector<SignedPlayerReconnectCredential> queued_credentials;
    TestCredentialVerifier credential_verifier;
    std::vector<PlayerReconnectPlan> plans;
    bool allow_enqueue = true;
    std::atomic<bool> outbound_callback_reentered{false};
    std::atomic<bool> pause_outbound{false}, outbound_entered{false}, release_outbound{false};
    PlayerReconnectControlPlaneDispatcher* dispatcher_ptr = nullptr;
    PlayerReconnectControlPlaneDispatcher dispatcher(
        {2}, identities,
        [&](dwe::core::SessionId session, ServerControlFrame frame) {
            if (dispatcher_ptr) {
                (void)dispatcher_ptr->bound_peers();
                (void)dispatcher_ptr->remembered_requests();
                outbound_callback_reentered.store(true, std::memory_order_relaxed);
            }
            if (pause_outbound.load(std::memory_order_acquire)) {
                outbound_entered.store(true, std::memory_order_release);
                while (!release_outbound.load(std::memory_order_acquire))
                    std::this_thread::yield();
            }
            std::lock_guard lock(outbound_mutex);
            outbound.emplace_back(session, std::move(frame));
            return true;
        },
        resolver, credential_verifier, [] { return std::uint64_t{1010}; },
        [&](dwe::core::SessionId, ServerID,
            const PlayerReconnectControlMessage& request,
            SignedPlayerReconnectCredential credential,
            const PlayerReconnectPlan& plan,
            std::chrono::steady_clock::time_point) {
            if (!allow_enqueue) return false;
            queued.push_back(request);
            queued_credentials.push_back(std::move(credential));
            plans.push_back(plan);
            return true;
        });
    dispatcher_ptr = &dispatcher;

    const auto now = std::chrono::steady_clock::time_point{} + std::chrono::seconds(10);
    ControlPlaneServiceEvent authenticated;
    authenticated.kind = ControlPlaneServiceEventKind::PeerAuthenticated;
    authenticated.session = 77;
    authenticated.server = {1};
    check(dispatcher.consume(authenticated, now) ==
              PlayerReconnectDispatchResult::PeerBound,
          "bind only the authenticated requester session");

    PlayerReconnectControlMessage request;
    request.kind = PlayerReconnectControlKind::Request;
    request.request_id = 501;
    request.player = 9001;
    request.region = {20};
    request.requester = {1};
    request.target = {2};
    request.ownership_epoch = 1;
    ServerControlFrame frame = make_v2_frame(request);
    ControlPlaneServiceEvent received;
    received.kind = ControlPlaneServiceEventKind::FrameReceived;
    received.session = 77;
    received.frame = frame;

    check(dispatcher.consume(received, now) ==
              PlayerReconnectDispatchResult::RequestQueued,
          "valid request for the current local owner enters the world queue");
    check(queued.size() == 1 && queued_credentials.size() == 1 &&
          queued_credentials.front().claims.issuer == ServerID{44} &&
          plans.size() == 1 &&
          plans.front().status == PlayerReconnectStatus::LocalAuthority &&
          plans.front().region == RegionID{20} &&
          plans.front().ownership_epoch == 1,
          "queued work carries a freshly resolved local-authority plan");

    auto invalid_signature = request;
    invalid_signature.request_id = 504;
    received.frame = make_v2_frame(invalid_signature, false);
    check(dispatcher.consume(received, now + std::chrono::milliseconds(8)) ==
              PlayerReconnectDispatchResult::RequestRejected && queued.size() == 1,
          "invalid delegated signature is rejected before queue admission");

    auto unsigned_v1 = request;
    unsigned_v1.request_id = 505;
    const auto legacy_wire = PlayerReconnectControlCodec::encode(unsigned_v1);
    received.frame = {ServerControlFrameKind::Reconnect,
                      legacy_wire.value_or(std::vector<std::uint8_t>{})};
    check(dispatcher.consume(received, now + std::chrono::milliseconds(9)) ==
              PlayerReconnectDispatchResult::RequestRejected && queued.size() == 1,
          "unsigned DWRC v1 is rejected without downgrade");
    received.frame = frame;

    check(dispatcher.consume(received, now + std::chrono::milliseconds(1)) ==
              PlayerReconnectDispatchResult::DuplicateRejected,
          "duplicate request ID is not enqueued twice");

    auto colliding_player = request;
    colliding_player.player = 9002;
    received.frame = make_v2_frame(colliding_player);
    check(dispatcher.consume(received, now + std::chrono::milliseconds(2)) ==
              PlayerReconnectDispatchResult::DuplicateRejected &&
          queued.size() == 1 && queued.front().player == 9001,
          "same requester and request ID cannot be replayed with a different player claim");
    received.frame = frame;
    check(outbound.size() == 1 && outbound_callback_reentered.load(std::memory_order_relaxed),
          "outbound callback runs without dispatcher state mutex held");
    PlayerReconnectControlMessage response;
    check(outbound.size() == 1 &&
          PlayerReconnectControlCodec::decode(outbound.back().second.payload, response) &&
          response.kind == PlayerReconnectControlKind::Rejected &&
          response.reason == static_cast<std::uint8_t>(PlayerReconnectRejectReason::Replay),
          "duplicate response identifies replay rejection");

    auto fabricated = request;
    fabricated.request_id = 9999;
    check(!dispatcher.respond(77, fabricated, PlayerReconnectControlKind::Accepted),
          "cannot respond for a request that was never admitted");
    outbound_callback_reentered.store(false, std::memory_order_relaxed);
    check(dispatcher.respond(77, request, PlayerReconnectControlKind::Accepted) &&
          outbound_callback_reentered.load(std::memory_order_relaxed),
          "world-thread response callback runs outside dispatcher state mutex");
    check(outbound.size() == 2 &&
          PlayerReconnectControlCodec::decode(outbound.back().second.payload, response) &&
          response.kind == PlayerReconnectControlKind::Accepted &&
          response.requester == ServerID{1} && response.target == ServerID{2},
          "response preserves original routing identity in reverse transport direction");

    auto stale = request;
    stale.request_id = 502;
    stale.ownership_epoch = 9;
    received.frame = make_v2_frame(stale);
    check(dispatcher.consume(received, now + std::chrono::milliseconds(2)) ==
              PlayerReconnectDispatchResult::RequestRejected,
          "stale ownership epoch is not queued");
    check(PlayerReconnectControlCodec::decode(outbound.back().second.payload, response) &&
          response.kind == PlayerReconnectControlKind::Retry &&
          response.reason == static_cast<std::uint8_t>(PlayerReconnectRejectReason::StaleRoute),
          "stale route receives retry response");

    auto queue_full = request;
    queue_full.request_id = 503;
    received.frame = make_v2_frame(queue_full);
    allow_enqueue = false;
    check(dispatcher.consume(received, now + std::chrono::milliseconds(3)) ==
              PlayerReconnectDispatchResult::CapacityRejected,
          "host queue rejection does not mark request as admitted");
    allow_enqueue = true;
    check(dispatcher.consume(received, now + std::chrono::milliseconds(4)) ==
              PlayerReconnectDispatchResult::RequestQueued,
          "request can retry with same ID after transient queue pressure");

    ControlPlaneServiceEvent disconnected;
    disconnected.kind = ControlPlaneServiceEventKind::PeerDisconnected;
    disconnected.session = 77;
    check(dispatcher.consume(disconnected, now + std::chrono::milliseconds(5)) ==
              PlayerReconnectDispatchResult::PeerUnbound,
          "disconnect retires only the ephemeral peer binding");
    identities.peers.emplace(78, AuthenticatedServerPeer{78, {1}});
    authenticated.session = 78;
    check(dispatcher.consume(authenticated, now + std::chrono::milliseconds(6)) ==
              PlayerReconnectDispatchResult::PeerBound,
          "same authenticated server can reconnect on a new session");
    received.session = 78;
    received.frame = frame;
    check(dispatcher.consume(received, now + std::chrono::milliseconds(7)) ==
              PlayerReconnectDispatchResult::DuplicateRejected,
          "request replay remains blocked across a new transport session");

    // A graceful retirement starts before the transport reports final closure.
    // The dispatcher must stop accepting work from that session immediately.
    ControlPlaneServiceEvent retirement_started;
    retirement_started.kind = ControlPlaneServiceEventKind::PeerRetirementStarted;
    retirement_started.session = 78;
    check(dispatcher.consume(retirement_started, now + std::chrono::milliseconds(8)) ==
              PlayerReconnectDispatchResult::PeerUnbound,
          "graceful peer retirement immediately removes the reconnect binding");
    check(dispatcher.consume(received, now + std::chrono::milliseconds(9)) ==
              PlayerReconnectDispatchResult::RequestRejected,
          "retiring peer cannot submit reconnect work during TLS grace period");
    identities.peers.emplace(80, AuthenticatedServerPeer{80, {1}});
    authenticated.session = 80;
    check(dispatcher.consume(authenticated, now + std::chrono::milliseconds(10)) ==
              PlayerReconnectDispatchResult::PeerBound,
          "replacement authenticated session binds while old session retires");
    received.session = 80;

    check(dispatcher.expire(now + std::chrono::seconds(31)) == 2,
          "deduplication records expire after their bounded lifetime");
    check(dispatcher.consume(received, now + std::chrono::seconds(31)) ==
              PlayerReconnectDispatchResult::RequestQueued,
          "expired request ID may be reused after deduplication TTL");

    ControlPlaneServiceEvent wrong_peer;
    wrong_peer.kind = ControlPlaneServiceEventKind::FrameReceived;
    wrong_peer.session = 999;
    wrong_peer.frame = frame;
    check(dispatcher.consume(wrong_peer, now + std::chrono::seconds(32)) ==
              PlayerReconnectDispatchResult::RequestRejected,
          "unbound session cannot submit reconnect work");

    // Multiple authenticated servers share one serialized dispatcher consumer. The
    // same request ID is independent across requester identities, not globally unique.
    identities.peers.emplace(79, AuthenticatedServerPeer{79, {3}});
    authenticated.session = 79;
    authenticated.server = {3};
    check(dispatcher.consume(authenticated, now + std::chrono::seconds(33)) ==
              PlayerReconnectDispatchResult::PeerBound,
          "bind a second authenticated requester server");
    auto second_server_request = request;
    second_server_request.player = 9003;
    second_server_request.requester = {3};
    second_server_request.request_id = 501;
    received.session = 79;
    received.frame = make_v2_frame(second_server_request);
    check(dispatcher.consume(received, now + std::chrono::seconds(34)) ==
              PlayerReconnectDispatchResult::RequestQueued && queued.size() == 4 &&
          queued.back().requester == ServerID{3} && queued.back().player == 9003,
          "different authenticated servers may independently use the same request ID");

    // Exercise the real cross-thread boundary: duplicate control-plane receives and
    // world-thread responses concurrently inspect/update dispatcher state.
    auto concurrent_request = second_server_request;
    concurrent_request.request_id = 777;
    received.frame = make_v2_frame(concurrent_request);
    check(dispatcher.consume(received, now + std::chrono::seconds(35)) ==
              PlayerReconnectDispatchResult::RequestQueued,
          "seed request for concurrent response/duplicate test");
    std::atomic<bool> start{false};
    std::atomic<int> concurrent_failures{0};
    std::thread response_thread([&] {
        while (!start.load(std::memory_order_acquire)) {}
        for (int i = 0; i < 256; ++i)
            if (!dispatcher.respond(79, concurrent_request,
                                    PlayerReconnectControlKind::Accepted))
                concurrent_failures.fetch_add(1, std::memory_order_relaxed);
    });
    std::thread duplicate_thread([&] {
        while (!start.load(std::memory_order_acquire)) {}
        for (int i = 0; i < 256; ++i)
            if (dispatcher.consume(received, now + std::chrono::seconds(35)) !=
                PlayerReconnectDispatchResult::DuplicateRejected)
                concurrent_failures.fetch_add(1, std::memory_order_relaxed);
    });
    start.store(true, std::memory_order_release);
    response_thread.join();
    duplicate_thread.join();
    check(concurrent_failures.load(std::memory_order_relaxed) == 0,
          "concurrent response and duplicate operations remain consistent");

    // Once respond() commits to sending, peer retirement must wait until the send
    // callback completes. The callback may still inspect dispatcher state safely.
    pause_outbound.store(true, std::memory_order_release);
    outbound_entered.store(false, std::memory_order_release);
    release_outbound.store(false, std::memory_order_release);
    std::atomic<bool> gated_response_result{false};
    std::thread gated_response([&] {
        gated_response_result.store(
            dispatcher.respond(79, concurrent_request, PlayerReconnectControlKind::Accepted),
            std::memory_order_release);
    });
    while (!outbound_entered.load(std::memory_order_acquire))
        std::this_thread::yield();
    auto gated_disconnect_event = authenticated;
    gated_disconnect_event.session = 79;
    gated_disconnect_event.kind = ControlPlaneServiceEventKind::PeerDisconnected;
    std::atomic<bool> gated_disconnect_done{false};
    std::thread gated_disconnect([&] {
        (void)dispatcher.consume(gated_disconnect_event, now + std::chrono::seconds(35));
        gated_disconnect_done.store(true, std::memory_order_release);
    });
    std::this_thread::yield();
    check(!gated_disconnect_done.load(std::memory_order_acquire),
          "peer disconnect cannot overtake an in-progress committed response send");
    release_outbound.store(true, std::memory_order_release);
    gated_response.join();
    gated_disconnect.join();
    pause_outbound.store(false, std::memory_order_release);
    check(gated_response_result.load(std::memory_order_acquire) &&
          gated_disconnect_done.load(std::memory_order_acquire) &&
          dispatcher.bound_peers() == 1,
          "response send completes before peer lifecycle retirement commits");

    // Rejection responses share the lifecycle gate with accepted responses.
    // Rebind the test peer and pause an actual replay rejection while disconnect races it.
    check(dispatcher.consume(authenticated, now + std::chrono::seconds(35)) ==
              PlayerReconnectDispatchResult::PeerBound,
          "peer can rebind before the replay-rejection lifecycle race");
    received.session = 79;
    received.frame = make_v2_frame(concurrent_request);
    pause_outbound.store(true, std::memory_order_release);
    outbound_entered.store(false, std::memory_order_release);
    release_outbound.store(false, std::memory_order_release);
    std::atomic<PlayerReconnectDispatchResult> gated_rejection_result{
        PlayerReconnectDispatchResult::Ignored};
    std::thread gated_rejection([&] {
        gated_rejection_result.store(
            dispatcher.consume(received, now + std::chrono::seconds(36)),
            std::memory_order_release);
    });
    while (!outbound_entered.load(std::memory_order_acquire))
        std::this_thread::yield();
    std::atomic<bool> rejection_disconnect_done{false};
    std::thread rejection_disconnect([&] {
        (void)dispatcher.consume(gated_disconnect_event, now + std::chrono::seconds(36));
        rejection_disconnect_done.store(true, std::memory_order_release);
    });
    std::this_thread::yield();
    check(!rejection_disconnect_done.load(std::memory_order_acquire),
          "peer disconnect cannot overtake an in-progress replay rejection send");
    release_outbound.store(true, std::memory_order_release);
    gated_rejection.join();
    rejection_disconnect.join();
    pause_outbound.store(false, std::memory_order_release);
    check(gated_rejection_result.load(std::memory_order_acquire) ==
              PlayerReconnectDispatchResult::DuplicateRejected &&
          rejection_disconnect_done.load(std::memory_order_acquire) &&
          dispatcher.bound_peers() == 1,
          "replay rejection send completes before peer lifecycle retirement commits");

    // A retired session must not emit another rejection after the lifecycle race.
    auto replay_on_79 = request;
    replay_on_79.request_id = 779;
    received.frame = make_v2_frame(replay_on_79);
    const auto outbound_before_stale_replay = outbound.size();
    check(dispatcher.consume(received, now + std::chrono::seconds(37)) ==
              PlayerReconnectDispatchResult::RequestRejected &&
          outbound.size() == outbound_before_stale_replay,
          "unbound session cannot trigger an outbound replay rejection");

    // Verifier callbacks run unlocked. Duplicate and disconnect races must not
    // bypass the reservation or enqueue work for a retired transport session.
    std::atomic<bool> verifier_reentered{false}, pause_verifier{false};
    std::atomic<bool> verifier_entered{false}, release_verifier{false};
    credential_verifier.on_verify = [&] {
        (void)dispatcher.bound_peers();
        (void)dispatcher.remembered_requests();
        verifier_reentered.store(true, std::memory_order_relaxed);
        if (pause_verifier.load(std::memory_order_acquire)) {
            verifier_entered.store(true, std::memory_order_release);
            while (!release_verifier.load(std::memory_order_acquire))
                std::this_thread::yield();
        }
    };
    auto verification_race_request = second_server_request;
    verification_race_request.request_id = 779;
    received.session = 79;
    received.frame = make_v2_frame(verification_race_request);
    pause_verifier.store(true, std::memory_order_release);
    std::atomic<PlayerReconnectDispatchResult> verification_result{
        PlayerReconnectDispatchResult::Ignored};
    std::thread verification_thread([&] {
        verification_result.store(
            dispatcher.consume(received, now + std::chrono::seconds(37)),
            std::memory_order_release);
    });
    while (!verifier_entered.load(std::memory_order_acquire))
        std::this_thread::yield();
    check(dispatcher.consume(received, now + std::chrono::seconds(37)) ==
              PlayerReconnectDispatchResult::DuplicateRejected,
          "in-flight verification reservation rejects a concurrent duplicate");
    auto retire_verifying_peer = authenticated;
    retire_verifying_peer.session = 79;
    retire_verifying_peer.kind = ControlPlaneServiceEventKind::PeerDisconnected;
    check(dispatcher.consume(retire_verifying_peer, now + std::chrono::seconds(37)) ==
              PlayerReconnectDispatchResult::PeerUnbound,
          "disconnect proceeds while verifier callback is paused");
    release_verifier.store(true, std::memory_order_release);
    verification_thread.join();
    pause_verifier.store(false, std::memory_order_release);
    check(verifier_reentered.load(std::memory_order_relaxed) &&
          verification_result.load(std::memory_order_acquire) ==
              PlayerReconnectDispatchResult::RequestRejected,
          "verifier re-entry is safe and stale verification cannot enqueue after disconnect");
    authenticated.kind = ControlPlaneServiceEventKind::PeerAuthenticated;
    check(dispatcher.consume(authenticated, now + std::chrono::seconds(38)) ==
              PlayerReconnectDispatchResult::PeerBound,
          "peer can rebind after stale verification reservation is retired");

    // Expiry also invalidates a request whose credential callback is still running.
    auto expiring_verification_request = second_server_request;
    expiring_verification_request.request_id = 780;
    received.frame = make_v2_frame(expiring_verification_request);
    verifier_entered.store(false, std::memory_order_release);
    release_verifier.store(false, std::memory_order_release);
    pause_verifier.store(true, std::memory_order_release);
    std::atomic<PlayerReconnectDispatchResult> expiring_verification_result{
        PlayerReconnectDispatchResult::Ignored};
    std::thread expiring_verification_thread([&] {
        expiring_verification_result.store(
            dispatcher.consume(received, now + std::chrono::seconds(39)),
            std::memory_order_release);
    });
    while (!verifier_entered.load(std::memory_order_acquire))
        std::this_thread::yield();
    (void)dispatcher.expire(now + std::chrono::seconds(70));
    release_verifier.store(true, std::memory_order_release);
    expiring_verification_thread.join();
    pause_verifier.store(false, std::memory_order_release);
    check(expiring_verification_result.load(std::memory_order_acquire) ==
              PlayerReconnectDispatchResult::RequestRejected,
          "expired in-flight verification cannot continue to resolver or enqueue");
    check(dispatcher.bound_peers() >= 1,
          "expiring an in-flight request does not unbind its authenticated peer");



    // Concurrent identical requests must produce one queue admission only.
    auto burst_request = second_server_request;
    burst_request.request_id = 778;
    received.frame = make_v2_frame(burst_request);
    std::atomic<int> burst_queued{0};
    std::atomic<int> burst_duplicates{0};
    std::atomic<int> burst_unexpected{0};
    std::atomic<bool> burst_start{false};
    std::vector<std::thread> burst_threads;
    for (int worker = 0; worker < 8; ++worker) {
        burst_threads.emplace_back([&] {
            while (!burst_start.load(std::memory_order_acquire)) {}
            for (int i = 0; i < 64; ++i) {
                const auto result = dispatcher.consume(
                    received, now + std::chrono::seconds(36));
                if (result == PlayerReconnectDispatchResult::RequestQueued)
                    burst_queued.fetch_add(1, std::memory_order_relaxed);
                else if (result == PlayerReconnectDispatchResult::DuplicateRejected)
                    burst_duplicates.fetch_add(1, std::memory_order_relaxed);
                else
                    burst_unexpected.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    burst_start.store(true, std::memory_order_release);
    for (auto& worker : burst_threads) worker.join();
    check(burst_queued.load(std::memory_order_relaxed) == 1 &&
          burst_duplicates.load(std::memory_order_relaxed) == 511 &&
          burst_unexpected.load(std::memory_order_relaxed) == 0 &&
          queued.size() == 6,
          "concurrent identical-request burst admits exactly once and rejects all replays");


    // A small deduplication capacity must fail closed without evicting live keys.
    std::atomic<int> bounded_admissions{0};
    std::atomic<bool> pause_first_enqueue{false};
    std::atomic<bool> first_enqueue_entered{false};
    std::atomic<bool> release_first_enqueue{false};
    std::atomic<bool> enqueue_callback_reentered{false};
    PlayerReconnectControlPlaneDispatcher* bounded_dispatcher_ptr = nullptr;
    PlayerReconnectDispatcherLimits bounded_limits;
    bounded_limits.max_peers = 1;
    bounded_limits.max_pending_requests = 2;
    bounded_limits.request_deduplication_ttl = std::chrono::milliseconds(1000);
    PlayerReconnectControlPlaneDispatcher bounded_dispatcher(
        {2}, identities,
        [&](dwe::core::SessionId session, ServerControlFrame response) {
            std::lock_guard lock(outbound_mutex);
            outbound.emplace_back(session, std::move(response));
            return true;
        },
        resolver, credential_verifier, [] { return std::uint64_t{1010}; },
        [&](dwe::core::SessionId, ServerID,
            const PlayerReconnectControlMessage& callback_request,
            SignedPlayerReconnectCredential, const PlayerReconnectPlan&,
            std::chrono::steady_clock::time_point) {
            if (bounded_dispatcher_ptr) {
                (void)bounded_dispatcher_ptr->remembered_requests();
                (void)bounded_dispatcher_ptr->bound_peers();
                enqueue_callback_reentered.store(true, std::memory_order_relaxed);
            }
            if (pause_first_enqueue.load(std::memory_order_relaxed) &&
                callback_request.request_id == 8801) {
                first_enqueue_entered.store(true, std::memory_order_release);
                while (!release_first_enqueue.load(std::memory_order_acquire))
                    std::this_thread::yield();
            }
            bounded_admissions.fetch_add(1, std::memory_order_relaxed);
            return true;
        }, bounded_limits);
    bounded_dispatcher_ptr = &bounded_dispatcher;
    check(bounded_dispatcher.consume(authenticated, now) ==
              PlayerReconnectDispatchResult::PeerBound,
          "bounded dispatcher binds peer within peer capacity");
    
    // The peer limit is independent of request-deduplication capacity.
    identities.peers.emplace(78, AuthenticatedServerPeer{78, {3}});
    auto second_authenticated = authenticated;
    second_authenticated.session = 78;
    second_authenticated.server = {3};
    check(bounded_dispatcher.consume(second_authenticated, now) ==
              PlayerReconnectDispatchResult::CapacityRejected &&
          bounded_dispatcher.bound_peers() == 1,
          "peer capacity rejects an additional authenticated session");

    auto bounded_one = request;
    bounded_one.request_id = 8801;
    pause_first_enqueue.store(true, std::memory_order_relaxed);
    auto first_received = received;
    first_received.frame = make_v2_frame(bounded_one);
    std::atomic<PlayerReconnectDispatchResult> first_result{
        PlayerReconnectDispatchResult::Ignored};
    std::thread first_enqueue_thread([&] {
        first_result.store(bounded_dispatcher.consume(first_received, now),
                           std::memory_order_release);
    });
    while (!first_enqueue_entered.load(std::memory_order_acquire))
        std::this_thread::yield();

    received.frame = make_v2_frame(bounded_one);
    check(bounded_dispatcher.consume(received, now) ==
              PlayerReconnectDispatchResult::DuplicateRejected,
          "in-flight reservation rejects a concurrent duplicate");
    auto bounded_two = request;
    bounded_two.request_id = 8802;
    received.frame = make_v2_frame(bounded_two);
    check(bounded_dispatcher.consume(received, now) ==
              PlayerReconnectDispatchResult::RequestQueued,
          "bounded dispatcher admits second unique request up to capacity while first enqueue is in flight");
    auto bounded_three = request;
    bounded_three.request_id = 8803;
    received.frame = make_v2_frame(bounded_three);
    check(bounded_dispatcher.consume(received, now) ==
              PlayerReconnectDispatchResult::CapacityRejected &&
          bounded_dispatcher.remembered_requests() == 1 &&
          bounded_admissions.load(std::memory_order_relaxed) == 1,
          "in-flight reservations count against bounded deduplication capacity");
    release_first_enqueue.store(true, std::memory_order_release);
    first_enqueue_thread.join();
    pause_first_enqueue.store(false, std::memory_order_relaxed);
    check(first_result.load(std::memory_order_acquire) ==
              PlayerReconnectDispatchResult::RequestQueued &&
          bounded_dispatcher.remembered_requests() == 2 &&
          enqueue_callback_reentered.load(std::memory_order_relaxed),
          "enqueue callback runs outside the state mutex and commits its reservation");
    received.frame = make_v2_frame(bounded_one);
    check(bounded_dispatcher.consume(received, now) ==
              PlayerReconnectDispatchResult::DuplicateRejected &&
          bounded_dispatcher.remembered_requests() == 2,
          "full capacity still recognizes existing replay keys");
    check(bounded_dispatcher.expire(now + std::chrono::milliseconds(1001)) == 2,
          "bounded deduplication entries expire at configured TTL");
    received.frame = make_v2_frame(bounded_three);
    check(bounded_dispatcher.consume(received, now + std::chrono::milliseconds(1001)) ==
              PlayerReconnectDispatchResult::RequestQueued &&
          bounded_dispatcher.remembered_requests() == 1 &&
          bounded_admissions.load(std::memory_order_relaxed) == 3,
          "capacity becomes available after TTL expiration");

    auto peer_disconnected_event = authenticated;
    peer_disconnected_event.kind = ControlPlaneServiceEventKind::PeerDisconnected;
    check(bounded_dispatcher.consume(peer_disconnected_event, now +
              std::chrono::milliseconds(1002)) ==
              PlayerReconnectDispatchResult::PeerUnbound &&
          bounded_dispatcher.bound_peers() == 0,
          "disconnect releases the authenticated peer slot");
    check(bounded_dispatcher.consume(second_authenticated, now +
              std::chrono::milliseconds(1003)) ==
              PlayerReconnectDispatchResult::PeerBound &&
          bounded_dispatcher.bound_peers() == 1,
          "a different authenticated peer can bind after slot release");

    // Resolver callbacks run outside dispatcher state lock but are serialized with
    // each other. Disconnect invalidates the reservation before the result is committed.
    TestPeers resolver_identities;
    resolver_identities.peers.emplace(90, AuthenticatedServerPeer{90, {1}});
    TestReconnectResolver test_resolver;
    TestCredentialVerifier resolver_verifier;
    PlayerReconnectControlPlaneDispatcher* resolver_dispatcher_ptr = nullptr;
    std::atomic<bool> resolver_reentered{false}, pause_resolver{false};
    std::atomic<bool> resolver_entered{false}, release_resolver{false};
    std::atomic<bool> throw_from_resolver{false};
    std::atomic<int> resolver_enqueues{0};
    PlayerReconnectControlPlaneDispatcher resolver_dispatcher(
        {2}, resolver_identities,
        [](dwe::core::SessionId, ServerControlFrame) { return true; },
        test_resolver, resolver_verifier, [] { return std::uint64_t{1010}; },
        [&](dwe::core::SessionId, ServerID,
            const PlayerReconnectControlMessage&, SignedPlayerReconnectCredential,
            const PlayerReconnectPlan&, std::chrono::steady_clock::time_point) {
            resolver_enqueues.fetch_add(1, std::memory_order_relaxed);
            return true;
        });
    resolver_dispatcher_ptr = &resolver_dispatcher;
    test_resolver.on_resolve = [&](dwe::network::PlayerId player, ServerID local_server) {
        (void)resolver_dispatcher_ptr->bound_peers();
        (void)resolver_dispatcher_ptr->remembered_requests();
        resolver_reentered.store(true, std::memory_order_relaxed);
        if (throw_from_resolver.load(std::memory_order_acquire))
            throw std::runtime_error("injected resolver failure");
        if (pause_resolver.load(std::memory_order_acquire)) {
            resolver_entered.store(true, std::memory_order_release);
            while (!release_resolver.load(std::memory_order_acquire))
                std::this_thread::yield();
        }
        return PlayerReconnectPlan{
            PlayerReconnectStatus::LocalAuthority, player, {20}, local_server, 1};
    };
    auto resolver_peer_up = authenticated;
    resolver_peer_up.session = 90;
    check(resolver_dispatcher.consume(resolver_peer_up, now) ==
              PlayerReconnectDispatchResult::PeerBound,
          "resolver test binds authenticated peer");
    auto resolver_request = request;
    resolver_request.request_id = 9901;
    resolver_request.requester = {1};
    resolver_request.target = {2};
    received.session = 90;
    received.frame = make_v2_frame(resolver_request);
    pause_resolver.store(true, std::memory_order_release);
    std::atomic<PlayerReconnectDispatchResult> resolver_result{
        PlayerReconnectDispatchResult::Ignored};
    std::thread resolver_thread([&] {
        resolver_result.store(resolver_dispatcher.consume(received, now),
                              std::memory_order_release);
    });
    while (!resolver_entered.load(std::memory_order_acquire))
        std::this_thread::yield();
    check(resolver_dispatcher.consume(received, now) ==
              PlayerReconnectDispatchResult::DuplicateRejected,
          "in-flight resolver reservation rejects a concurrent duplicate");
    auto resolver_peer_down = resolver_peer_up;
    resolver_peer_down.kind = ControlPlaneServiceEventKind::PeerDisconnected;
    check(resolver_dispatcher.consume(resolver_peer_down, now) ==
              PlayerReconnectDispatchResult::PeerUnbound,
          "disconnect proceeds while resolver callback is paused");
    release_resolver.store(true, std::memory_order_release);
    resolver_thread.join();
    pause_resolver.store(false, std::memory_order_release);
    check(resolver_reentered.load(std::memory_order_relaxed) &&
          resolver_result.load(std::memory_order_acquire) ==
              PlayerReconnectDispatchResult::RequestRejected &&
          resolver_enqueues.load(std::memory_order_relaxed) == 0,
          "resolver re-entry is safe and stale routing result cannot enqueue after disconnect");

    // Expiry while resolve() is paused must invalidate the reservation just like
    // expiry during credential verification; the authenticated peer remains bound.
    check(resolver_dispatcher.consume(resolver_peer_up, now + std::chrono::seconds(1)) ==
              PlayerReconnectDispatchResult::PeerBound,
          "resolver peer can rebind after disconnect race");
    auto expiring_resolver_request = resolver_request;
    expiring_resolver_request.request_id = 9902;
    received.frame = make_v2_frame(expiring_resolver_request);
    resolver_entered.store(false, std::memory_order_release);
    release_resolver.store(false, std::memory_order_release);
    pause_resolver.store(true, std::memory_order_release);
    std::atomic<PlayerReconnectDispatchResult> expiring_resolver_result{
        PlayerReconnectDispatchResult::Ignored};
    std::thread expiring_resolver_thread([&] {
        expiring_resolver_result.store(
            resolver_dispatcher.consume(received, now + std::chrono::seconds(2)),
            std::memory_order_release);
    });
    while (!resolver_entered.load(std::memory_order_acquire))
        std::this_thread::yield();
    (void)resolver_dispatcher.expire(now + std::chrono::seconds(33));
    release_resolver.store(true, std::memory_order_release);
    expiring_resolver_thread.join();
    pause_resolver.store(false, std::memory_order_release);
    check(expiring_resolver_result.load(std::memory_order_acquire) ==
              PlayerReconnectDispatchResult::RequestRejected &&
          resolver_dispatcher.bound_peers() == 1 &&
          resolver_enqueues.load(std::memory_order_relaxed) == 0,
          "expired in-flight resolver cannot enqueue and does not unbind its peer");

    // Resolver exceptions propagate but release only their own reservation, allowing
    // a retry with the same request ID after the resolver recovers.
    auto throwing_resolver_request = resolver_request;
    throwing_resolver_request.request_id = 9903;
    received.frame = make_v2_frame(throwing_resolver_request);
    throw_from_resolver.store(true, std::memory_order_release);
    bool resolver_exception_propagated = false;
    try {
        (void)resolver_dispatcher.consume(received, now + std::chrono::seconds(3));
    } catch (const std::runtime_error&) {
        resolver_exception_propagated = true;
    }
    throw_from_resolver.store(false, std::memory_order_release);
    check(resolver_exception_propagated,
          "resolver exception propagates to the caller");
    check(resolver_dispatcher.consume(received, now + std::chrono::seconds(4)) ==
              PlayerReconnectDispatchResult::RequestQueued &&
          resolver_enqueues.load(std::memory_order_relaxed) == 1,
          "resolver exception rolls back its reservation so the request can retry");


    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Player reconnect control-plane dispatcher tests: PASS\n";
    return failures ? 1 : 0;
}
