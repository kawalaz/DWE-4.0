#pragma once

#include "dwe/world/ControlPlaneServiceEvents.h"
#include "dwe/world/PlayerReconnectControlPlaneAdapter.h"
#include "dwe/world/PlayerReconnectResolver.h"
#include "dwe/world/PlayerReconnectControlPlaneV2.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace dwe::world {

struct PlayerReconnectDispatcherLimits {
    std::size_t max_peers{256};
    std::size_t max_pending_requests{4096};
    std::chrono::milliseconds request_deduplication_ttl{30000};
};

enum class PlayerReconnectDispatchResult : std::uint8_t {
    Ignored,
    PeerBound,
    PeerUnbound,
    RequestQueued,
    DuplicateRejected,
    RequestRejected,
    CapacityRejected
};

enum class PlayerReconnectRejectReason : std::uint8_t {
    InvalidAssignment = 1,
    StaleRoute = 2,
    NotCurrentOwner = 3,
    RegionTransition = 4,
    QueueFull = 5,
    Replay = 6,
    Expired = 7
};

// Serializes dispatcher state across control-plane consumers and response handling.
// External callbacks run without state_mutex_: read-only queries are allowed, but callbacks
// must not recursively dispatch events or mutate this dispatcher.
// The enqueue callback MUST enqueue immutable work for later world-thread processing;
// it must not create sessions or mutate world state here. The world-thread handler must
// re-run PlayerReconnectResolver immediately before admitting a new player session.
class PlayerReconnectControlPlaneDispatcher {
public:
    using QueueFn = std::function<bool(
        dwe::core::SessionId, ServerID, const PlayerReconnectControlMessage&,
        SignedPlayerReconnectCredential, const PlayerReconnectPlan&,
        std::chrono::steady_clock::time_point)>;

    PlayerReconnectControlPlaneDispatcher(
        ServerID local_server, const IAuthenticatedServerTransport& identity_source,
        PlayerReconnectControlPlaneAdapter::QueueFn send,
        const IPlayerReconnectResolver& resolver,
        const IPlayerReconnectCredentialVerifier& credential_verifier,
        std::function<std::uint64_t()> unix_clock, QueueFn enqueue,
        PlayerReconnectDispatcherLimits limits = {},
        PlayerReconnectControlV2Limits v2_limits = {})
        : local_server_(local_server),
          adapter_(local_server, identity_source, std::move(send)),
          identity_source_(identity_source), resolver_(resolver),
          credential_verifier_(credential_verifier), unix_clock_(std::move(unix_clock)),
          enqueue_(std::move(enqueue)), limits_(limits), v2_limits_(v2_limits) {
        if (!local_server_ || !enqueue_ || !unix_clock_ || limits_.max_peers == 0 ||
            limits_.max_pending_requests == 0 ||
            limits_.request_deduplication_ttl.count() <= 0)
            throw std::invalid_argument("invalid player reconnect dispatcher configuration");
    }

    PlayerReconnectDispatchResult consume(
        const ControlPlaneServiceEvent& event,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        // Lifecycle events and outbound responses share a gate. Acquire it before
        // state_mutex_ so a disconnect cannot overtake a response already committed
        // for transmission, and callbacks may still perform read-only state queries.
        std::unique_lock<std::mutex> lifecycle_lock(peer_lifecycle_mutex_, std::defer_lock);
        if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated ||
            event.kind == ControlPlaneServiceEventKind::PeerDisconnected ||
            event.kind == ControlPlaneServiceEventKind::PeerConnectFailed ||
            event.kind == ControlPlaneServiceEventKind::PeerRemoved ||
            event.kind == ControlPlaneServiceEventKind::PeerRetirementStarted ||
            event.kind == ControlPlaneServiceEventKind::PeerRetired)
            lifecycle_lock.lock();
        std::unique_lock lock(state_mutex_);
        expire_locked(now);
        switch (event.kind) {
        case ControlPlaneServiceEventKind::PeerAuthenticated:
            return bind(event.session, event.server);
        case ControlPlaneServiceEventKind::PeerDisconnected:
        case ControlPlaneServiceEventKind::PeerConnectFailed:
        case ControlPlaneServiceEventKind::PeerRemoved:
        case ControlPlaneServiceEventKind::PeerRetirementStarted:
        case ControlPlaneServiceEventKind::PeerRetired:
            return unbind(event.session);
        case ControlPlaneServiceEventKind::FrameReceived:
            return receive(lock, event.session, event.frame, now);
        default:
            return PlayerReconnectDispatchResult::Ignored;
        }
    }

    // Called only after the world-thread handler has made the final admission decision.
    // Accepted means a player session was actually admitted, not merely queued here.
    bool respond(dwe::core::SessionId session,
                 const PlayerReconnectControlMessage& request,
                 PlayerReconnectControlKind response,
                 std::uint8_t reason = 0) const {
        // Lock order is peer_lifecycle_mutex_ -> state_mutex_, matching disconnect.
        // Keep the lifecycle gate until the transport callback completes.
        std::unique_lock lifecycle_lock(peer_lifecycle_mutex_);
        std::unique_lock lock(state_mutex_);
        if (request.kind != PlayerReconnectControlKind::Request ||
            (response != PlayerReconnectControlKind::Accepted &&
             response != PlayerReconnectControlKind::Rejected &&
             response != PlayerReconnectControlKind::Retry) ||
            reason > 7 ||
            (response == PlayerReconnectControlKind::Accepted && reason != 0))
            return false;
        const auto peer = peers_.find(session);
        const auto seen = seen_requests_.find(
            RequestKey{request.requester.value, request.request_id});
        if (peer == peers_.end() || peer->second != request.requester ||
            seen == seen_requests_.end() ||
            seen->second.player != request.player ||
            seen->second.region != request.region ||
            seen->second.epoch != request.ownership_epoch)
            return false;
        PlayerReconnectControlMessage message = request;
        message.kind = response;
        message.reason = reason;
        lock.unlock();
        return adapter_.send(session, message);
    }

    std::size_t expire(
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        std::lock_guard lock(state_mutex_);
        return expire_locked(now);
    }

    std::size_t bound_peers() const {
        std::lock_guard lock(state_mutex_);
        return peers_.size();
    }
    std::size_t remembered_requests() const {
        std::lock_guard lock(state_mutex_);
        return seen_requests_.size();
    }

private:
    std::size_t expire_locked(std::chrono::steady_clock::time_point now) {
        std::size_t removed = 0;
        for (auto it = seen_requests_.begin(); it != seen_requests_.end();) {
            if (now < it->second.expires) { ++it; continue; }
            it = seen_requests_.erase(it);
            ++removed;
        }
        // A reservation must not keep consuming bounded capacity after its TTL.
        // The callback that owns it will observe the missing reservation when it
        // returns and must discard its stale result.
        for (auto it = in_flight_requests_.begin(); it != in_flight_requests_.end();) {
            if (now < it->second.deadline) { ++it; continue; }
            it = in_flight_requests_.erase(it);
        }
        return removed;
    }

    using RequestKey = std::pair<std::uint64_t, std::uint64_t>;

    struct SeenRequest {
        dwe::network::PlayerId player{0};
        RegionID region{};
        std::uint64_t epoch{0};
        std::chrono::steady_clock::time_point expires{};
    };
    struct InFlightRequest {
        std::uint64_t reservation{0};
        dwe::core::SessionId session{0};
        std::chrono::steady_clock::time_point deadline{};
    };

    PlayerReconnectDispatchResult bind(dwe::core::SessionId session, ServerID event_server) {
        if (!session || !event_server) return PlayerReconnectDispatchResult::RequestRejected;
        const auto peer = identity_source_.authenticated_peer(session);
        if (!peer || peer->session != session || peer->server != event_server ||
            !peer->server || peer->server == local_server_)
            return PlayerReconnectDispatchResult::RequestRejected;
        const auto existing = peers_.find(session);
        if (existing != peers_.end())
            return existing->second == event_server
                ? PlayerReconnectDispatchResult::PeerBound
                : PlayerReconnectDispatchResult::RequestRejected;
        if (peers_.size() >= limits_.max_peers)
            return PlayerReconnectDispatchResult::CapacityRejected;
        peers_.emplace(session, event_server);
        return PlayerReconnectDispatchResult::PeerBound;
    }

    PlayerReconnectDispatchResult unbind(dwe::core::SessionId session) {
        const auto found = peers_.find(session);
        if (found == peers_.end()) return PlayerReconnectDispatchResult::Ignored;
        peers_.erase(found);
        for (auto it = in_flight_requests_.begin(); it != in_flight_requests_.end();) {
            if (it->second.session == session) it = in_flight_requests_.erase(it);
            else ++it;
        }
        // Keep deduplication entries across transport-session retirement. The key is
        // the authenticated requester identity, not the ephemeral SessionId, so a
        // reconnecting peer cannot replay a recently admitted request on a new session.
        return PlayerReconnectDispatchResult::PeerUnbound;
    }

    PlayerReconnectDispatchResult reject(
        std::unique_lock<std::mutex>& lock, dwe::core::SessionId session,
        const PlayerReconnectControlMessage& request,
        PlayerReconnectControlKind kind, PlayerReconnectRejectReason reason,
        PlayerReconnectDispatchResult result) const {
        const auto message = response_message(request, kind,
            static_cast<std::uint8_t>(reason));
        // Drop state_mutex_ before acquiring the lifecycle gate to preserve the
        // global lock order (lifecycle gate -> state mutex). Revalidate after
        // acquiring the gate: a disconnect may have won while we were unlocked.
        lock.unlock();
        std::unique_lock lifecycle_lock(peer_lifecycle_mutex_);
        lock.lock();
        const auto peer = peers_.find(session);
        const bool still_bound = peer != peers_.end() &&
                                 peer->second == request.requester;
        lock.unlock();
        if (still_bound)
            (void)adapter_.send(session, message);
        lock.lock();
        return result;
    }

    static PlayerReconnectControlMessage response_message(
        const PlayerReconnectControlMessage& request,
        PlayerReconnectControlKind kind, std::uint8_t reason) {
        auto response = request;
        response.kind = kind;
        response.reason = reason;
        return response;
    }

    PlayerReconnectDispatchResult receive(
        std::unique_lock<std::mutex>& lock, dwe::core::SessionId session,
        const ServerControlFrame& frame,
        std::chrono::steady_clock::time_point now) {
        if (frame.kind != ServerControlFrameKind::Reconnect)
            return PlayerReconnectDispatchResult::Ignored;
        const auto bound = peers_.find(session);
        if (bound == peers_.end())
            return PlayerReconnectDispatchResult::RequestRejected;

        // Reconnect admission is v2-only: unsigned DWRC v1 frames are deliberately
        // not decoded here, so there is no compatibility downgrade on this path.
        PlayerReconnectControlEnvelopeV2 envelope;
        if (!PlayerReconnectControlCodecV2::decode(frame.payload, envelope, v2_limits_))
            return PlayerReconnectDispatchResult::RequestRejected;

        const auto authenticated = identity_source_.authenticated_peer(session);
        auto& request = envelope.message;
        if (!authenticated || authenticated->session != session ||
            authenticated->server != bound->second ||
            request.kind != PlayerReconnectControlKind::Request ||
            request.requester != authenticated->server ||
            request.target != local_server_)
            return PlayerReconnectDispatchResult::RequestRejected;

        const RequestKey key{request.requester.value, request.request_id};
        if (seen_requests_.contains(key) || in_flight_requests_.contains(key))
            return reject(lock, session, request, PlayerReconnectControlKind::Rejected,
                          PlayerReconnectRejectReason::Replay,
                          PlayerReconnectDispatchResult::DuplicateRejected);
        if (seen_requests_.size() + in_flight_requests_.size() >= limits_.max_pending_requests)
            return reject(lock, session, request, PlayerReconnectControlKind::Retry,
                          PlayerReconnectRejectReason::QueueFull,
                          PlayerReconnectDispatchResult::CapacityRejected);

        const auto deadline = now + limits_.request_deduplication_ttl;
        auto reservation = ++next_reservation_id_;
        if (reservation == 0) reservation = ++next_reservation_id_;
        in_flight_requests_.emplace(key, InFlightRequest{reservation, session, deadline});

        // Clock and signature verification are host callbacks; reserve first, then
        // execute both outside the dispatcher mutex.
        PlayerReconnectCredentialStatus credential_status{};
        try {
            lock.unlock();
            const auto unix_now = unix_clock_();
            credential_status = verify_player_reconnect_credential(
                envelope.credential, request, unix_now, credential_verifier_,
                v2_limits_.credential_policy);
            lock.lock();
        } catch (...) {
            if (!lock.owns_lock()) lock.lock();
            const auto pending = in_flight_requests_.find(key);
            if (pending != in_flight_requests_.end() &&
                pending->second.reservation == reservation)
                in_flight_requests_.erase(pending);
            throw;
        }

        const auto verified = in_flight_requests_.find(key);
        const auto current_peer = peers_.find(session);
        if (verified == in_flight_requests_.end() ||
            verified->second.reservation != reservation ||
            verified->second.session != session || verified->second.deadline <= now ||
            current_peer == peers_.end() || current_peer->second != authenticated->server) {
            if (verified != in_flight_requests_.end() &&
                verified->second.reservation == reservation)
                in_flight_requests_.erase(verified);
            return PlayerReconnectDispatchResult::RequestRejected;
        }
        if (credential_status != PlayerReconnectCredentialStatus::Valid) {
            in_flight_requests_.erase(verified);
            return PlayerReconnectDispatchResult::RequestRejected;
        }

        const auto release_reservation = [&] {
            const auto pending = in_flight_requests_.find(key);
            if (pending != in_flight_requests_.end() &&
                pending->second.reservation == reservation)
                in_flight_requests_.erase(pending);
        };
        PlayerReconnectPlan plan;
        try {
            // Resolver dependencies are host-owned routing state and must remain serialized.
            // This mutex serializes resolver calls from this dispatcher while allowing
            // disconnect/expiry/read-only dispatcher operations to proceed independently.
            lock.unlock();
            {
                std::lock_guard resolver_lock(resolver_mutex_);
                plan = resolver_.resolve(request.player, local_server_);
            }
            lock.lock();
        } catch (...) {
            if (!lock.owns_lock()) lock.lock();
            release_reservation();
            throw;
        }

        // A peer may disconnect or the reservation may expire while routing is resolved.
        const auto resolved = in_flight_requests_.find(key);
        const auto resolved_peer = peers_.find(session);
        if (resolved == in_flight_requests_.end() ||
            resolved->second.reservation != reservation ||
            resolved->second.session != session || resolved->second.deadline <= now ||
            resolved_peer == peers_.end() || resolved_peer->second != authenticated->server) {
            release_reservation();
            return PlayerReconnectDispatchResult::RequestRejected;
        }
        if (plan.status == PlayerReconnectStatus::RegionMigrating ||
            plan.status == PlayerReconnectStatus::RegionUnavailable ||
            plan.status == PlayerReconnectStatus::RoutingNotReady ||
            plan.status == PlayerReconnectStatus::RouteMissing ||
            plan.status == PlayerReconnectStatus::LocalAdmissionDenied) {
            release_reservation();
            return reject(lock, session, request, PlayerReconnectControlKind::Retry,
                          PlayerReconnectRejectReason::RegionTransition,
                          PlayerReconnectDispatchResult::RequestRejected);
        }
        if (plan.status == PlayerReconnectStatus::AssignmentMissing ||
            plan.status == PlayerReconnectStatus::InvalidPlayer) {
            release_reservation();
            return reject(lock, session, request, PlayerReconnectControlKind::Rejected,
                          PlayerReconnectRejectReason::InvalidAssignment,
                          PlayerReconnectDispatchResult::RequestRejected);
        }
        if (plan.status != PlayerReconnectStatus::LocalAuthority ||
            plan.owner != local_server_) {
            release_reservation();
            return reject(lock, session, request, PlayerReconnectControlKind::Retry,
                          PlayerReconnectRejectReason::NotCurrentOwner,
                          PlayerReconnectDispatchResult::RequestRejected);
        }
        if (plan.region != request.region || plan.ownership_epoch != request.ownership_epoch) {
            release_reservation();
            return reject(lock, session, request, PlayerReconnectControlKind::Retry,
                          PlayerReconnectRejectReason::StaleRoute,
                          PlayerReconnectDispatchResult::RequestRejected);
        }

        // Keep the reservation through the enqueue handoff; only enqueue runs unlocked.
        lock.unlock();
        bool enqueued = false;
        try {
            enqueued = enqueue_(session, request.requester, request,
                                std::move(envelope.credential), plan, deadline);
        } catch (...) {
            lock.lock();
            const auto pending = in_flight_requests_.find(key);
            if (pending != in_flight_requests_.end() &&
                pending->second.reservation == reservation)
                in_flight_requests_.erase(pending);
            throw;
        }
        lock.lock();

        const auto pending = in_flight_requests_.find(key);
        if (pending == in_flight_requests_.end() ||
            pending->second.reservation != reservation ||
            pending->second.session != session)
            return PlayerReconnectDispatchResult::RequestRejected;
        in_flight_requests_.erase(pending);
        if (!enqueued)
            return reject(lock, session, request, PlayerReconnectControlKind::Retry,
                          PlayerReconnectRejectReason::QueueFull,
                          PlayerReconnectDispatchResult::CapacityRejected);

        seen_requests_.emplace(key, SeenRequest{
            request.player, request.region, request.ownership_epoch,
            deadline});
        return PlayerReconnectDispatchResult::RequestQueued;
    }

    // Serializes peer retirement against a response whose send has been committed.
    // Always acquire this before state_mutex_.
    mutable std::mutex peer_lifecycle_mutex_;
    mutable std::mutex state_mutex_;
    // Routing stores are serialized by the host; this additionally serializes
    // resolver calls originating from concurrent dispatcher consumers.
    mutable std::mutex resolver_mutex_;
    ServerID local_server_{};
    PlayerReconnectControlPlaneAdapter adapter_;
    const IAuthenticatedServerTransport& identity_source_;
    const IPlayerReconnectResolver& resolver_;
    const IPlayerReconnectCredentialVerifier& credential_verifier_;
    std::function<std::uint64_t()> unix_clock_;
    QueueFn enqueue_;
    PlayerReconnectDispatcherLimits limits_;
    PlayerReconnectControlV2Limits v2_limits_;
    std::map<dwe::core::SessionId, ServerID> peers_;
    std::map<RequestKey, SeenRequest> seen_requests_;
    std::map<RequestKey, InFlightRequest> in_flight_requests_;
    std::uint64_t next_reservation_id_{0};
};

} // namespace dwe::world
