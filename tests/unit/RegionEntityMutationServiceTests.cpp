#include "dwe/world/RegionEntityMutationService.h"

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
    check(directory.register_server({71}), "register initial owner");
    check(directory.register_server({72}), "register successor");
    check(migration.assign_region({700}, {71}), "assign region");

    RegionRoutingBootstrap bootstrap(migration);
    bootstrap.start();
    check(bootstrap.advance().ready(), "routing bootstrap completes");
    RegionRoutingAdmissionGate gate(bootstrap, migration);
    EntityRegistry entities;
    SpatialHashGrid spatial(10.0);
    RegionEntityMutationService mutations(gate, entities, spatial);

    const auto created = mutations.create({700}, {71}, 1, EntityType::Actor,
                                          {1}, {5.0, 0.0, 0.0});
    check(created.has_value(), "current owner creates region entity");
    const auto* entity = created ? entities.find(*created) : nullptr;
    check(entity && entity->region == RegionID{700} &&
          entity->state.position.x == 5.0,
          "created entity carries the authorized region and position");
    check(created && spatial.query({5.0, 0.0, 0.0}, 0.0).size() == 1,
          "created entity is indexed for replication visibility");

    check(created && mutations.update({700}, {71}, 1, *created,
                                      {25.0, 0.0, 0.0}, {2.0, 0.0, 0.0}),
          "current owner updates region entity");
    entity = created ? entities.find(*created) : nullptr;
    check(entity && entity->state.position.x == 25.0 &&
          entity->state.velocity.x == 2.0 && entity->state.revision == 2,
          "entity state and revision advance on update");
    check(created && spatial.query({25.0, 0.0, 0.0}, 0.0).size() == 1 &&
          spatial.query({5.0, 0.0, 0.0}, 0.0).empty(),
          "spatial index follows authoritative movement");

    check(created && !mutations.update({701}, {71}, 1, *created, {30.0, 0.0, 0.0}),
          "entity cannot be mutated through a different region");
    check(created && !mutations.update({700}, {72}, 1, *created, {30.0, 0.0, 0.0}),
          "non-owner cannot mutate region entity");
    check(created && !mutations.update({700}, {71}, 2, *created, {30.0, 0.0, 0.0}),
          "stale or future epoch cannot mutate region entity");
    entity = created ? entities.find(*created) : nullptr;
    check(entity && entity->state.position.x == 25.0 && entity->state.revision == 2,
          "rejected mutations leave entity state unchanged");

    check(created && !mutations.update({700}, {71}, 1, *created,
                                       {NAN, 0.0, 0.0}),
          "non-finite entity position is rejected");
    entity = created ? entities.find(*created) : nullptr;
    check(entity && entity->state.position.x == 25.0,
          "invalid position does not alter entity state");

    check(migration.begin_migration({700}, {71}, {72}, 1),
          "begin ownership migration");
    check(created && !mutations.update({700}, {71}, 1, *created,
                                       {35.0, 0.0, 0.0}),
          "migration staging closes source mutations");
    check(migration.abort_migration({700}, {71}, 1),
          "abort migration restores source route");

    check(authority.transfer({700}, {71}, 1, {72}),
          "simulate authoritative epoch transfer");
    check(created && !mutations.update({700}, {71}, 1, *created,
                                       {45.0, 0.0, 0.0}),
          "stale source is fenced by live authority lease");
    check(!migration.is_authority({700}, {72}, 2),
          "target waits for local route reconciliation");
    check(migration.reconcile_region({700}),
          "publish new authoritative route");
    check(created && mutations.update({700}, {72}, 2, *created,
                                      {45.0, 0.0, 0.0}),
          "new owner mutates after route reconciliation");

    check(created && !mutations.destroy({701}, {72}, 2, *created),
          "destroy rejects mismatched region");
    check(created && mutations.destroy({700}, {72}, 2, *created),
          "current owner destroys region entity");
    check(created && !entities.find(*created),
          "destroy removes entity from registry");
    check(created && spatial.query({45.0, 0.0, 0.0}, 0.0).empty(),
          "destroy removes entity from spatial replication index");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region entity mutation service tests: PASS\n";
    return failures ? 1 : 0;
}
