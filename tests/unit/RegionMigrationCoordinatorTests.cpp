#include "dwe/world/RegionMigrationCoordinator.h"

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

    check(migration.begin_migration({5}, {2}, {1}, 2),
          "begin migration while target is online");
    check(directory.set_server_availability({1}, ServerAvailability::Draining),
          "reserved target enters draining state");
    check(migration.commit_migration({5}, {2}, {1}, 2),
          "reserved draining target can complete migration");
    check(migration.is_authority({5}, {1}, 3), "draining target becomes authority");

    // The previous scenario intentionally left server 1 draining. Restore it before
    // using it as a new region owner and migration source in this independent recovery test.
    check(directory.set_server_availability({1}, ServerAvailability::Online),
          "restore source availability for recovery test");

    // Simulate a process crash after the shared authority CAS succeeds but before
    // this process publishes its local route. Recovery must trust the newer lease.
    check(migration.assign_region({6}, {1}), "assign recovery test region");
    check(migration.begin_migration({6}, {1}, {2}, 1),
          "begin recovery test migration");
    check(authority.transfer({6}, {1}, 1, {2}),
          "simulate authority CAS before local route publication");
    route = migration.lookup({6});
    check(route && route->owner == ServerID{1} &&
          route->status == RegionRouteStatus::Migrating,
          "local route remains stale before reconciliation");
    check(migration.reconcile_region({6}), "reconcile route from authority lease");
    route = migration.lookup({6});
    check(route && route->owner == ServerID{2} && route->epoch == 2 &&
          route->status == RegionRouteStatus::Active,
          "reconciliation publishes authoritative owner and epoch");
    check(!directory.reconcile_authority({6}, {1}, 1),
          "stale route update cannot roll back authority epoch");
    check(!directory.reconcile_authority({6}, {1}, 2),
          "same-epoch conflicting owner is rejected");
    check(migration.is_authority({6}, {2}, 2),
          "reconciled target is authoritative");

    // A restarted process may reconcile a valid lease before its owner reconnects.
    // Preserve the lease but keep routing unavailable until that server is online.
    WorldRegionDirectory restarted_directory;
    RegionMigrationCoordinator restarted_migration(authority, restarted_directory);
    check(restarted_directory.register_server({1}), "register offline lease owner");
    check(restarted_directory.register_server({2}), "register other server in restarted directory");
    check(restarted_directory.set_server_availability({1}, ServerAvailability::Offline),
          "mark lease owner offline during startup recovery");
    check(restarted_migration.reconcile_region({5}),
          "reconcile authoritative lease with offline owner");
    route = restarted_migration.lookup({5});
    check(route && route->owner == ServerID{1} && route->epoch == 3 &&
          route->status == RegionRouteStatus::Unavailable,
          "offline lease owner is preserved but route is unavailable");
    check(!restarted_migration.is_authority({5}, {1}, 3),
          "offline owner cannot serve as active authority");
    check(restarted_directory.set_server_availability({1}, ServerAvailability::Online),
          "lease owner reconnects");
    route = restarted_migration.lookup({5});
    check(route && route->owner == ServerID{1} && route->epoch == 3 &&
          route->status == RegionRouteStatus::Active,
          "route becomes active when preserved lease owner returns");
    check(restarted_migration.is_authority({5}, {1}, 3),
          "recovered lease owner regains serving authority");

    // Keyset pagination is bounded, ordered, and reports invalid leases without
    // stalling the cursor for the remainder of the registry.
    RegionAuthority paged_authority;
    WorldRegionDirectory paged_directory;
    RegionMigrationCoordinator paged_migration(paged_authority, paged_directory);
    check(paged_directory.register_server({1}), "register paged lease owner");
    check(paged_directory.set_server_availability({1}, ServerAvailability::Offline),
          "paged lease owner starts offline");
    check(paged_authority.assign({50}, {1}), "insert paged lease 50");
    check(paged_authority.assign({10}, {1}), "insert paged lease 10");
    check(paged_authority.assign({40}, {99}), "insert paged lease with unknown owner");
    check(paged_authority.assign({20}, {1}), "insert paged lease 20");
    check(paged_authority.assign({30}, {1}), "insert paged lease 30");
    check(!paged_authority.list_leases_after({}, 0), "reject zero page limit");
    check(!paged_authority.list_leases_after({}, kMaxRegionAuthorityPageSize + 1),
          "reject page limit above hard cap");
    auto first_page = paged_migration.reconcile_page({}, 2);
    check(first_page && first_page->processed == 2 && first_page->reconciled == 2 &&
          first_page->has_more && first_page->next_after == RegionID{20},
          "first page reconciles two ordered leases");
    auto second_page = paged_migration.reconcile_page(first_page->next_after, 2);
    check(second_page && second_page->processed == 2 && second_page->reconciled == 1 &&
          second_page->rejected_regions.size() == 1 &&
          second_page->rejected_regions.front() == RegionID{40} &&
          second_page->has_more && second_page->next_after == RegionID{40},
          "second page reports unknown owner and advances cursor");
    auto third_page = paged_migration.reconcile_page(second_page->next_after, 2);
    check(third_page && third_page->processed == 1 && third_page->reconciled == 1 &&
          !third_page->has_more && third_page->next_after == RegionID{50},
          "final page completes ordered reconciliation");
    route = paged_migration.lookup({10});
    check(route && route->owner == ServerID{1} && route->status == RegionRouteStatus::Unavailable,
          "paged reconciliation preserves offline owner as unavailable");
    check(paged_migration.lookup({40}) == std::nullopt,
          "unknown-owner lease is not published to local routing");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region migration coordinator tests: PASS\n";
    return failures ? 1 : 0;
}
