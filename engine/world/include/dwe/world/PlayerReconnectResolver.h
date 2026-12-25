#pragma once

#include "dwe/world/PlayerRegionAssignmentStore.h"
#include "dwe/world/RegionRoutingAdmissionGate.h"

#include <cstdint>

namespace dwe::world {

enum class PlayerReconnectStatus : std::uint8_t {
    InvalidPlayer,
    RoutingNotReady,
    AssignmentMissing,
    RouteMissing,
    RegionMigrating,
    RegionUnavailable,
    LocalAdmissionDenied,
    LocalAuthority,
    RemoteAuthority
};

struct PlayerReconnectPlan {
    PlayerReconnectStatus status{PlayerReconnectStatus::AssignmentMissing};
    dwe::network::PlayerId player{0};
    RegionID region{};
    ServerID owner{};
    std::uint64_t ownership_epoch{0};

    bool can_start_local_replication() const noexcept {
        return status == PlayerReconnectStatus::LocalAuthority;
    }
    bool must_route_to_remote_owner() const noexcept {
        return status == PlayerReconnectStatus::RemoteAuthority;
    }
};

class IPlayerReconnectResolver {
public:
    virtual ~IPlayerReconnectResolver() = default;
    virtual PlayerReconnectPlan resolve(dwe::network::PlayerId player,
                                        ServerID local_server) const = 0;
};

// Resolves a reconnect using stable authenticated identity and current routing state.
// It does not create sessions, mutate interest registries, or send snapshots: the host
// must first register the new authenticated transport session, then bind its fresh
// ClientID to the returned region/epoch and request a new snapshot. This keeps old
// session IDs, queued packets and ACK baselines out of the reconnect path.
class PlayerReconnectResolver final : public IPlayerReconnectResolver {
public:
    PlayerReconnectResolver(const IPlayerRegionAssignmentStore& assignments,
                            const RegionRoutingBootstrap& bootstrap,
                            const RegionMigrationCoordinator& migration,
                            const RegionRoutingAdmissionGate& admission)
        : assignments_(assignments), bootstrap_(bootstrap),
          migration_(migration), admission_(admission) {}

    PlayerReconnectPlan resolve(dwe::network::PlayerId player,
                                ServerID local_server) const override {
        PlayerReconnectPlan plan;
        plan.player = player;
        if (player == 0 || !local_server) {
            plan.status = PlayerReconnectStatus::InvalidPlayer;
            return plan;
        }
        if (!bootstrap_.status().ready()) {
            plan.status = PlayerReconnectStatus::RoutingNotReady;
            return plan;
        }
        if (!assignments_.region_for(player, plan.region)) {
            plan.status = PlayerReconnectStatus::AssignmentMissing;
            return plan;
        }

        const auto route = migration_.lookup(plan.region);
        if (!route) {
            plan.status = PlayerReconnectStatus::RouteMissing;
            return plan;
        }
        plan.owner = route->owner;
        plan.ownership_epoch = route->epoch;

        if (route->status == RegionRouteStatus::Migrating) {
            plan.status = PlayerReconnectStatus::RegionMigrating;
            return plan;
        }
        if (route->status == RegionRouteStatus::Unavailable) {
            plan.status = PlayerReconnectStatus::RegionUnavailable;
            return plan;
        }
        if (route->status != RegionRouteStatus::Active || !route->owner ||
            route->epoch == 0) {
            plan.status = PlayerReconnectStatus::RouteMissing;
            return plan;
        }

        if (route->owner != local_server) {
            plan.status = PlayerReconnectStatus::RemoteAuthority;
            return plan;
        }
        plan.status = admission_.can_serve_region(plan.region, local_server,
                                                   plan.ownership_epoch)
            ? PlayerReconnectStatus::LocalAuthority
            : PlayerReconnectStatus::LocalAdmissionDenied;
        return plan;
    }

private:
    const IPlayerRegionAssignmentStore& assignments_;
    const RegionRoutingBootstrap& bootstrap_;
    const RegionMigrationCoordinator& migration_;
    const RegionRoutingAdmissionGate& admission_;
};

} // namespace dwe::world
