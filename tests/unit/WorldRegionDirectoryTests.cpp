#include "dwe/world/WorldRegionDirectory.h"

#include <iostream>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) {
            std::cerr << "FAIL: " << message << '\n';
            ++failures;
        }
    };

    WorldRegionDirectory directory;
    check(!directory.register_server({0}), "zero server rejected");
    check(directory.register_server({10}), "register source server");
    check(directory.register_server({11}), "register target server");
    check(!directory.register_server({10}), "duplicate server rejected");
    check(!directory.set_server_availability(
              {10}, static_cast<ServerAvailability>(0xFF)),
          "unknown server availability value rejected");
    check(directory.server_availability({10}) == ServerAvailability::Online,
          "invalid availability update leaves server state unchanged");
    check(!directory.assign_region({7}, {10}, 0), "zero ownership epoch rejected");
    check(directory.assign_region({7}, {10}, 1), "initial region assignment");
    check(!directory.assign_region({7}, {11}, 1), "duplicate region owner rejected");

    auto route = directory.lookup({7});
    check(route && route->owner == ServerID{10} && route->epoch == 1 &&
          route->status == RegionRouteStatus::Active, "owner lookup");

    check(!directory.begin_migration({7}, {11}, {10}, 1), "wrong source rejected");
    check(!directory.begin_migration({7}, {10}, {11}, 2), "stale epoch rejected");
    check(directory.begin_migration({7}, {10}, {11}, 1), "migration begins");
    route = directory.lookup({7});
    check(route && route->owner == ServerID{10} &&
          route->status == RegionRouteStatus::Migrating &&
          route->migration_target == ServerID{11}, "old owner retained during migration");
    check(!directory.commit_migration({7}, {10}, {11}, 1, 3),
          "skipped epoch rejected");
    check(!directory.commit_migration({7}, {11}, {10}, 1, 2),
          "stale source rejected");
    check(directory.commit_migration({7}, {10}, {11}, 1, 2),
          "commit exact next epoch");
    check(!directory.commit_migration({7}, {10}, {11}, 1, 2),
          "duplicate commit rejected");

    route = directory.lookup({7});
    check(route && route->owner == ServerID{11} && route->epoch == 2 &&
          route->status == RegionRouteStatus::Active, "new owner lookup");
    check(!directory.begin_migration({7}, {10}, {11}, 2),
          "old owner cannot start another migration");

    check(directory.begin_migration({7}, {11}, {10}, 2), "second migration begins");
    check(directory.abort_migration({7}, {11}, 2), "migration abort");
    route = directory.lookup({7});
    check(route && route->owner == ServerID{11} && route->epoch == 2 &&
          route->status == RegionRouteStatus::Active && !route->migration_target,
          "abort preserves current owner and epoch");

    check(directory.begin_migration({7}, {11}, {10}, 2),
          "migration to draining target begins while target is online");
    check(directory.set_server_availability({10}, ServerAvailability::Draining),
          "target begins draining after reservation");
    check(directory.commit_migration({7}, {11}, {10}, 2, 3),
          "reserved migration can finish on a draining target");
    route = directory.lookup({7});
    check(route && route->owner == ServerID{10} && route->epoch == 3,
          "draining target becomes the new owner");

    check(directory.set_server_availability({11}, ServerAvailability::Draining),
          "mark old server draining");
    check(!directory.assign_region({8}, {11}, 1), "draining server rejects new region");
    check(directory.set_server_availability({10}, ServerAvailability::Offline),
          "mark current owner offline");
    route = directory.lookup({7});
    check(route && route->status == RegionRouteStatus::Unavailable &&
          route->owner == ServerID{10}, "offline owner is not silently reassigned");
    check(directory.set_server_availability({10}, ServerAvailability::Online),
          "server returns online");
    route = directory.lookup({7});
    check(route && route->status == RegionRouteStatus::Active,
          "route becomes available after server returns");
    check(!directory.lookup({999}), "unassigned region has no route");
    check(directory.server_count() == 2 && directory.region_count() == 1,
          "directory counts");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "World region directory tests: PASS\n";
    return failures ? 1 : 0;
}
