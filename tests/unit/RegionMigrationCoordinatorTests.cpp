#include "dwe/world/RegionMigrationCoordinator.h"

#include <iostream>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) {
            std::cerr << "FAIL: " << message << '\\n';
            ++failures;
        }
    };

    RegionAuthority authority;
    WorldRegionDirectory directory;
    RegionMigrationCoordinator migration(authority, directory);

    check(directory.register_server({1}), "register source");
    check(directory.register_server({2}), "register target");
    check(!migration.assign_region({0}, {1}), "reject zero region");
    check(!migration.assign_region({5}, {99}), "reject unknown server");
    check(migration.assign_region({5}, {1}), "assign region through coordinator");

    auto lease = authority.lease({5});
    auto route = migration.lookup({5});
    check(lease && lease->owner == ServerID{1} && lease->epoch == 1,
          "authority lease initialized");
    check(route && route->owner == ServerID{1} && route->epoch == 1,
          "directory mirrors authority lease");
    check(migration.is_authority({5}, {1}, 1), "source authority accepted");
    check(!migration.is_authority({5}, {2}, 1), "non-owner rejected");

    check(!migration.begin_migration({5}, {2}, {1}, 1), "wrong source rejected");
    check(!migration.begin_migration({5}, {1}, {2}, 2), "stale epoch rejected");
    check(migration.begin_migration({5}, {1}, {2}, 1), "begin migration");
    check(migration.is_authority({5}, {1}, 1),
          "source remains authority while route is migrating");
    check(!migration.is_authority({5}, {2}, 2), "target not authority before commit");

    check(directory.set_server_availability({2}, ServerAvailability::Offline),
          "target goes offline during handoff");
    check(!migration.commit_migration({5}, {1}, {2}, 1),
          "commit blocked when reserved target goes offline");
    lease = authority.lease({5});
    route = migration.lookup({5});
    check(lease && lease->owner == ServerID{1} && lease->epoch == 1,
          "failed preflight does not transfer authority");
    check(route && route->owner == ServerID{1} &&
          route->status == RegionRouteStatus::Migrating,
          "failed preflight keeps route staged");

    check(directory.set_server_availability({2}, ServerAvailability::Online),
          "target returns online");
    check(migration.commit_migration({5}, {1}, {2}, 1), "commit migration");
    lease = authority.lease({5});
    route = migration.lookup({5});
    check(lease && lease->owner == ServerID{2} && lease->epoch == 2,
          "authority transferred with next epoch");
    check(route && route->owner == ServerID{2} && route->epoch == 2 &&
          route->status == RegionRouteStatus::Active,
          "directory published matching new owner and epoch");
    check(!migration.is_authority({5}, {1}, 1), "old owner fenced");
    check(migration.is_authority({5}, {2}, 2), "new owner accepted");
    check(!migration.commit_migration({5}, {1}, {2}, 1),
          "duplicate stale commit rejected");

    check(migration.begin_migration({5}, {2}, {1}, 2), "begin second migration");
    check(migration.abort_migration({5}, {2}, 2), "abort second migration");
    check(migration.is_authority({5}, {2}, 2),
          "abort preserves current authority and epoch");

    check(directory.set_server_availability({1}, ServerAvailability::Draining),
          "target enters draining state");
    check(migration.begin_migration({5}, {2}, {1}, 2),
          "draining target reservation accepted only after it was online");
    check(migration.commit_migration({5}, {2}, {1}, 2),
          "reserved draining target can complete migration");
    check(migration.is_authority({5}, {1}, 3), "draining target becomes authority");

    if (failures) std::cerr << failures << " failure(s)\\n";
    else std::cout << "Region migration coordinator tests: PASS\\n";
    return failures ? 1 : 0;
}
