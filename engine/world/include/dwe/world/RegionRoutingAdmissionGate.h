#pragma once

#include "dwe/world/RegionRoutingBootstrap.h"

#include <cstdint>

namespace dwe::world {

// Host-side serving check. The host must call this at every region admission/routing
// boundary and still fence mutations with the current owner epoch. This helper does not
// install hooks into listeners, sessions, or the simulation scheduler.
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
               route->owner == local_server && route->epoch == expected_epoch;
    }

private:
    const RegionRoutingBootstrap& bootstrap_;
    const RegionMigrationCoordinator& coordinator_;
};

} // namespace dwe::world
