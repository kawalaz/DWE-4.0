#pragma once

#include "dwe/world/RegionRoutingBootstrap.h"

#include <cstdint>
#include <utility>

namespace dwe::world {

// Host-side serving and mutation checks. The host must call these at every region
// admission/commit boundary. Mutation callbacks are synchronous and receive the expected
// epoch so durable storage can enforce the same fence atomically with the write.
class RegionRoutingAdmissionGate {
public:
    RegionRoutingAdmissionGate(const RegionRoutingBootstrap& bootstrap,
                               const RegionMigrationCoordinator& coordinator)
        : bootstrap_(bootstrap), coordinator_(coordinator) {}

    bool can_serve_region(RegionID region, ServerID local_server,
                          std::uint64_t expected_epoch) const {
        if (!bootstrap_.status().ready() || !region || !local_server ||
            expected_epoch == 0) return false;

        const auto route = coordinator_.lookup(region);
        return route && route->status == RegionRouteStatus::Active &&
               route->owner == local_server && route->epoch == expected_epoch &&
               coordinator_.is_authority(region, local_server, expected_epoch);
    }

    // Re-check immediately before a synchronous authoritative mutation. The callback
    // receives (region, owner, epoch); persistent/distributed storage must compare the
    // epoch atomically as part of its own commit to close cross-process TOCTOU races.
    template <class CommitFn>
    bool commit_if_authoritative(RegionID region, ServerID local_server,
                                 std::uint64_t expected_epoch, CommitFn&& commit) const {
        if (!can_serve_region(region, local_server, expected_epoch)) return false;
        return static_cast<bool>(std::forward<CommitFn>(commit)(
            region, local_server, expected_epoch));
    }

private:
    const RegionRoutingBootstrap& bootstrap_;
    const RegionMigrationCoordinator& coordinator_;
};

} // namespace dwe::world
