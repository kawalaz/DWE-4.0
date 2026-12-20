#pragma once

#include "dwe/world/PlayerReconnectControlPlaneAdapter.h"
#include "dwe/world/PlayerReconnectCredential.h"
#include "dwe/world/PlayerReconnectResolver.h"
#include "dwe/world/RegionReplicationInterestRegistry.h"
#include "dwe/world/ReplicationSessionCoordinator.h"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <stdexcept>
#include <utility>

namespace dwe::world {

struct PlayerReconnectGameplayBinding {
    ClientID client{};
    dwe::core::SessionId session{0};
    Vec3 position{};
    double view_distance{0};
};

enum class PlayerReconnectProvisionStatus : std::uint8_t {
    Ready,
    Unauthorized,
    Unavailable
};

enum class PlayerReconnectAdmissionStatus : std::uint8_t {
    Accepted,
    Expired,
    InvalidRequest,
    RouteChanged,
    PlayerUnauthorized,
    GameplaySessionUnavailable,
    InvalidGameplayBinding,
    ReplicationRegistrationFailed,
    InterestRegistrationFailed,
    SnapshotPreparationFailed,
    AuthorityLost,
    AlreadyActive,
    CapacityRejected,
    CredentialRejected
};

struct PlayerReconnectWorldAdmissionLimits {
    std::size_t max_active_players{65536};
};

// Runs only on the serialized world/simulation thread. The provision callback is a
// security boundary: it must verify the delegated end-player identity/authorization
// and create or locate a fresh authenticated GAMEPLAY session on this server. The
// server-to-server mTLS control session is never a gameplay session and must never be
// passed to ReplicationSessionCoordinator::add_client().
class PlayerReconnectWorldThreadAdmission {
public:
    using Clock = std::chrono::steady_clock;
    // On Unauthorized/Unavailable the provisioner must leave no gameplay session
    // or other admission side effects behind. Ready returns the fresh binding.
    using ProvisionFn = std::function<PlayerReconnectProvisionStatus(
        const PlayerReconnectControlMessage&, PlayerReconnectGameplayBinding&)>;
    using RetireFn = std::function<void(const PlayerReconnectGameplayBinding&)>;

    PlayerReconnectWorldThreadAdmission(
        ServerID local_server, const PlayerReconnectResolver& resolver,
        const RegionRoutingAdmissionGate& admission,
        ReplicationSessionCoordinator& replication,
        RegionReplicationInterestRegistry& interests,
        ProvisionFn provision, RetireFn retire,
        const IPlayerReconnectCredentialVerifier& credential_verifier,
        std::function<std::uint64_t()> unix_clock,
        PlayerReconnectCredentialPolicy credential_policy = {},
        PlayerReconnectWorldAdmissionLimits limits = {})
        : local_server_(local_server), resolver_(resolver), admission_(admission),
          replication_(replication), interests_(interests),
          provision_(std::move(provision)), retire_(std::move(retire)),
          credential_verifier_(credential_verifier), unix_clock_(std::move(unix_clock)),
          credential_policy_(credential_policy), limits_(limits) {
        if (!local_server_ || !provision_ || !retire_ || !unix_clock_ ||
            limits_.max_active_players == 0)
            throw std::invalid_argument("invalid player reconnect world admission configuration");
    }

    PlayerReconnectAdmissionStatus admit(
        const PlayerReconnectControlMessage& request,
        const SignedPlayerReconnectCredential& credential,
        Clock::time_point deadline,
        Clock::time_point now = Clock::now()) {
        if (now >= deadline) return PlayerReconnectAdmissionStatus::Expired;
        const auto credential_status = verify_credential(request, credential);
        if (credential_status == PlayerReconnectCredentialStatus::Expired)
            return PlayerReconnectAdmissionStatus::Expired;
        if (credential_status != PlayerReconnectCredentialStatus::Valid)
            return PlayerReconnectAdmissionStatus::CredentialRejected;
        if (request.kind != PlayerReconnectControlKind::Request ||
            !request.request_id || !request.player || !request.region ||
            !request.requester || request.requester == local_server_ ||
            request.target != local_server_ || !request.ownership_epoch)
            return PlayerReconnectAdmissionStatus::InvalidRequest;
        if (active_.contains(request.player))
            return PlayerReconnectAdmissionStatus::AlreadyActive;
        if (active_.size() >= limits_.max_active_players)
            return PlayerReconnectAdmissionStatus::CapacityRejected;

        // Never trust the plan captured by the control-plane consumer thread. Routing
        // and the lease are resolved again immediately before world-thread admission.
        const auto plan = resolver_.resolve(request.player, local_server_);
        if (plan.status != PlayerReconnectStatus::LocalAuthority ||
            plan.owner != local_server_ || plan.region != request.region ||
            plan.ownership_epoch != request.ownership_epoch)
            return PlayerReconnectAdmissionStatus::RouteChanged;

        PlayerReconnectAdmissionStatus result = PlayerReconnectAdmissionStatus::AuthorityLost;
        admission_.commit_if_authoritative(
            request.region, local_server_, request.ownership_epoch,
            [&](RegionID, ServerID, std::uint64_t) {
                result = admit_under_current_lease(request, credential, deadline, now);
                return result == PlayerReconnectAdmissionStatus::Accepted;
            });
        return result;
    }

    // Called by the host's normal authenticated gameplay disconnect path. All three
    // indexes are retired on the same world thread; stale ACK/session state is removed
    // by ReplicationSessionCoordinator::remove_client().
    bool remove(dwe::network::PlayerId player) {
        const auto found = active_.find(player);
        if (found == active_.end()) return false;
        const auto binding = found->second;
        const bool interest_removed = interests_.unbind(binding.client);
        const bool replication_removed = replication_.remove_client(binding.client);
        retire_(binding);
        active_.erase(found);
        return interest_removed && replication_removed;
    }

    std::size_t active_count() const noexcept { return active_.size(); }

private:
    PlayerReconnectCredentialStatus verify_credential(
        const PlayerReconnectControlMessage& request,
        const SignedPlayerReconnectCredential& credential) const {
        return verify_player_reconnect_credential(
            credential, request, unix_clock_(), credential_verifier_, credential_policy_);
    }

    PlayerReconnectAdmissionStatus admit_under_current_lease(
        const PlayerReconnectControlMessage& request,
        const SignedPlayerReconnectCredential& credential,
        Clock::time_point deadline, Clock::time_point now) {
        if (now >= deadline) return PlayerReconnectAdmissionStatus::Expired;
        if (active_.contains(request.player))
            return PlayerReconnectAdmissionStatus::AlreadyActive;
        if (active_.size() >= limits_.max_active_players)
            return PlayerReconnectAdmissionStatus::CapacityRejected;

        PlayerReconnectGameplayBinding binding;
        const auto provisioned = provision_(request, binding);
        if (provisioned == PlayerReconnectProvisionStatus::Unauthorized)
            return PlayerReconnectAdmissionStatus::PlayerUnauthorized;
        if (provisioned != PlayerReconnectProvisionStatus::Ready)
            return PlayerReconnectAdmissionStatus::GameplaySessionUnavailable;
        if (Clock::now() >= deadline) {
            retire_(binding);
            return PlayerReconnectAdmissionStatus::Expired;
        }
        // Re-verify after provisioning: the credential may have expired while the
        // host identity/session service was creating the fresh gameplay binding.
        const auto post_provision_credential = verify_credential(request, credential);
        if (post_provision_credential != PlayerReconnectCredentialStatus::Valid) {
            retire_(binding);
            return post_provision_credential == PlayerReconnectCredentialStatus::Expired
                ? PlayerReconnectAdmissionStatus::Expired
                : PlayerReconnectAdmissionStatus::CredentialRejected;
        }
        // Provisioning may involve a host identity/session service. Re-read the route
        // and lease after that boundary before registering any replication state.
        const auto latest_plan = resolver_.resolve(request.player, local_server_);
        if (latest_plan.status != PlayerReconnectStatus::LocalAuthority ||
            latest_plan.owner != local_server_ || latest_plan.region != request.region ||
            latest_plan.ownership_epoch != request.ownership_epoch ||
            !admission_.can_serve_region(request.region, local_server_,
                                         request.ownership_epoch)) {
            retire_(binding);
            return PlayerReconnectAdmissionStatus::AuthorityLost;
        }
        if (!binding.client || binding.session == 0 ||
            !std::isfinite(binding.position.x) ||
            !std::isfinite(binding.position.y) ||
            !std::isfinite(binding.position.z) ||
            !std::isfinite(binding.view_distance) || binding.view_distance <= 0) {
            retire_(binding);
            return PlayerReconnectAdmissionStatus::InvalidGameplayBinding;
        }

        if (!replication_.add_client(binding.client, binding.session,
                                     binding.position, binding.view_distance)) {
            retire_(binding);
            return PlayerReconnectAdmissionStatus::ReplicationRegistrationFailed;
        }
        if (!replication_.set_client_scope(binding.client, request.region,
                                           request.ownership_epoch)) {
            replication_.remove_client(binding.client);
            retire_(binding);
            return PlayerReconnectAdmissionStatus::ReplicationRegistrationFailed;
        }
        if (!interests_.bind(binding.client, request.region)) {
            replication_.remove_client(binding.client);
            retire_(binding);
            return PlayerReconnectAdmissionStatus::InterestRegistrationFailed;
        }

        // A partial transport send is still an admitted session: the coordinator
        // retains the exact snapshot batch for flush_pending(). A zero-chunk failure
        // means no usable snapshot batch could be prepared, so roll back admission.
        ReplicationSendResult snapshot;
        try {
            snapshot = replication_.send_snapshot(binding.client);
        } catch (...) {
            interests_.unbind(binding.client);
            replication_.remove_client(binding.client);
            retire_(binding);
            return PlayerReconnectAdmissionStatus::SnapshotPreparationFailed;
        }
        if (!snapshot.complete() && snapshot.total_chunks == 0) {
            interests_.unbind(binding.client);
            replication_.remove_client(binding.client);
            retire_(binding);
            return PlayerReconnectAdmissionStatus::SnapshotPreparationFailed;
        }

        active_.emplace(request.player, binding);
        return PlayerReconnectAdmissionStatus::Accepted;
    }

    ServerID local_server_{};
    const PlayerReconnectResolver& resolver_;
    const RegionRoutingAdmissionGate& admission_;
    ReplicationSessionCoordinator& replication_;
    RegionReplicationInterestRegistry& interests_;
    ProvisionFn provision_;
    RetireFn retire_;
    const IPlayerReconnectCredentialVerifier& credential_verifier_;
    std::function<std::uint64_t()> unix_clock_;
    PlayerReconnectCredentialPolicy credential_policy_;
    PlayerReconnectWorldAdmissionLimits limits_;
    std::map<dwe::network::PlayerId, PlayerReconnectGameplayBinding> active_;
};

} // namespace dwe::world
