#include "dwe/world/RegionReplicationServerBridge.h"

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
    check(directory.register_server({81}), "register source");
    check(directory.register_server({82}), "register successor");
    check(migration.assign_region({800}, {81}), "assign region");

    RegionRoutingBootstrap bootstrap(migration);
    bootstrap.start();
    check(bootstrap.advance().ready(), "bootstrap is ready");
    RegionRoutingAdmissionGate gate(bootstrap, migration);

    EntityRegistry entities;
    const auto in_region = entities.create(EntityType::Actor, {1}, {800}, {5, 0, 0});
    const auto in_other_region = entities.create(EntityType::Actor, {1}, {801}, {6, 0, 0});
    SpatialHashGrid spatial(10.0);
    spatial.upsert(in_region, {5, 0, 0});
    spatial.upsert(in_other_region, {6, 0, 0});

    ReplicationManager region_replication;
    check(region_replication.add_client({1}, {0, 0, 0}, 100),
          "add region-scoped replication client");
    ReplicationOutbox outbox;
    check(outbox.configure({1}, 1024 * 1024, 1024 * 1024),
          "configure bounded replication outbox");

    const auto first = queue_region_replication_batch(
        gate, {800}, {81}, 1, region_replication, {1},
        entities, spatial, outbox);
    check(first.complete(), "current owner queues region snapshot");
    check(first.batch.kind == ReplicationKind::Snapshot &&
          first.batch.entities.size() == 1 &&
          first.batch.entities.front().id == in_region,
          "region snapshot excludes entities owned by another region");
    check(outbox.queued({1}) > 0, "accepted region batch enters outbox");

    const auto queued_before_rejection = outbox.queued({1});
    const auto stale = queue_region_replication_batch(
        gate, {800}, {81}, 2, region_replication, {1},
        entities, spatial, outbox);
    check(!stale.authorized && !stale.complete(),
          "stale epoch is rejected before building or publishing");
    check(outbox.queued({1}) == queued_before_rejection,
          "stale epoch does not enqueue packets");

    check(migration.begin_migration({800}, {81}, {82}, 1),
          "begin region migration");
    const auto migrating = queue_region_replication_batch(
        gate, {800}, {81}, 1, region_replication, {1},
        entities, spatial, outbox);
    check(!migrating.authorized,
          "migration staging closes source replication publication");
    check(outbox.queued({1}) == queued_before_rejection,
          "migration staging does not enqueue packets");
    check(migration.abort_migration({800}, {81}, 1),
          "abort migration restores source authority");

    if (failures) std::cerr << failures << " failure(s)\\n";
    else std::cout << "Region replication publication tests: PASS\\n";
    return failures ? 1 : 0;
}
