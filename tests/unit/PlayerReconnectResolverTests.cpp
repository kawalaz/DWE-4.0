#include "dwe/world/PlayerReconnectResolver.h"

#include <iostream>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\\n'; ++failures; }
    };

    RegionAuthority authority;
    WorldRegionDirectory directory;
    check(directory.register_server({1}), "register local server");
    check(directory.register_server({2}), "register remote server");
    check(directory.register_server({3}), "register unavailable server");
    RegionMigrationCoordinator migration(authority, directory);
    check(migration.assign_region({10}, {1}), "assign local region");
    check(migration.assign_region({20}, {2}), "assign remote region");
    check(migration.assign_region({30}, {3}), "assign future unavailable region");

    RegionRoutingBootstrap bootstrap(migration);
    RegionRoutingAdmissionGate admission(bootstrap, migration);
    InMemoryPlayerRegionAssignmentStore assignments;
    check(assignments.assign(1001, {10}), "assign local player's region");
    check(assignments.assign(1002, {20}), "assign remote player's region");
    check(assignments.assign(1003, {30}), "assign unavailable player's region");

    PlayerReconnectResolver resolver(assignments, bootstrap, migration, admission);
    check(resolver.resolve(1001, {1}).status ==
              PlayerReconnectStatus::RoutingNotReady,
          "reconnect is blocked before routing bootstrap");

    bootstrap.start();
    while (bootstrap.status().state == RegionRoutingBootstrapState::Reconciling)
        bootstrap.advance();
    check(bootstrap.status().ready(), "routing bootstrap reconciles all leases");

    auto local = resolver.resolve(1001, {1});
    check(local.status == PlayerReconnectStatus::LocalAuthority &&
              local.can_start_local_replication() && local.region == RegionID{10} &&
              local.owner == ServerID{1} && local.ownership_epoch == 1,
          "local reconnect plan carries authoritative region and epoch");

    auto remote = resolver.resolve(1002, {1});
    check(remote.status == PlayerReconnectStatus::RemoteAuthority &&
              remote.must_route_to_remote_owner() && remote.owner == ServerID{2} &&
              remote.ownership_epoch == 1,
          "remote reconnect plan directs host to current owner");

    check(directory.set_server_availability({3}, ServerAvailability::Offline),
          "mark region owner offline");
    auto unavailable = resolver.resolve(1003, {1});
    check(unavailable.status == PlayerReconnectStatus::RegionUnavailable &&
              unavailable.owner == ServerID{3} && unavailable.ownership_epoch == 1,
          "offline owner is not mistaken for a usable remote route");

    check(migration.begin_migration({10}, {1}, {2}, 1),
          "begin migration for local player's region");
    auto migrating = resolver.resolve(1001, {1});
    check(migrating.status == PlayerReconnectStatus::RegionMigrating &&
              migrating.owner == ServerID{1} && migrating.ownership_epoch == 1,
          "reconnect does not start replication while region is migrating");

    check(resolver.resolve(0, {1}).status == PlayerReconnectStatus::InvalidPlayer,
          "anonymous identity cannot restore a persistent player assignment");
    check(resolver.resolve(1001, {}).status == PlayerReconnectStatus::InvalidPlayer,
          "missing local server identity is rejected");
    check(resolver.resolve(9999, {1}).status == PlayerReconnectStatus::AssignmentMissing,
          "unknown player assignment is reported distinctly");

    if (failures) std::cerr << failures << " failure(s)\\n";
    else std::cout << "Player reconnect resolver tests: PASS\\n";
    return failures ? 1 : 0;
}
