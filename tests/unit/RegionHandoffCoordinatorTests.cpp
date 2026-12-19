#include "dwe/world/RegionHandoffCoordinator.h"

#include <iostream>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    RegionAuthority authority;
    WorldRegionDirectory directory;
    RegionMigrationCoordinator migration(authority, directory);
    check(directory.register_server({1}), "register source");
    check(directory.register_server({2}), "register target");
    check(migration.assign_region({7}, {1}), "assign source region");

    RegionStateTransferLimits limits;
    limits.max_chunk_bytes = 128;
    RegionStateSnapshot snapshot{{7}, {1}, 1, 10, {}};
    auto package = make_region_state_transfer(snapshot, {2}, limits);
    check(package.has_value(), "create empty-region snapshot package");
    if (!package) return 1;

    RegionStateTransferReceiver receiver({2}, {1}, 1, limits);
    RegionHandoffCoordinator handoff(migration, receiver);
    check(handoff.begin({7}, {1}, {2}, 1), "begin handoff");
    check(handoff.phase() == RegionHandoffPhase::Preparing, "preparing phase");
    auto wrong = package->manifest;
    wrong.source_epoch = 2;
    check(!handoff.begin_snapshot(wrong), "reject snapshot from stale epoch");
    check(handoff.begin_snapshot(package->manifest), "begin valid snapshot");
    for (std::size_t i = 0; i < package->chunks.size(); ++i)
        handoff.accept_snapshot_chunk(i, package->chunks[i]);
    bool snapshot_staged = false;
    check(handoff.stage_snapshot([&](const RegionStateSnapshot& received) {
        snapshot_staged = received.sequence == 10 && received.entities.empty();
        return snapshot_staged;
    }), "stage complete snapshot");
    check(snapshot_staged && handoff.phase() == RegionHandoffPhase::SnapshotStaged,
          "snapshot remains isolated before activation");

    bool frozen = false;
    check(!handoff.freeze_source([] { return false; }), "freeze failure keeps source phase");
    check(handoff.freeze_source([&] { frozen = true; return true; }), "freeze source");
    check(frozen && handoff.phase() == RegionHandoffPhase::SourceFrozen, "source frozen");

    int applied = 0;
    check(!handoff.apply_final_delta(12, [&](std::uint64_t) { ++applied; return true; }),
          "reject delta sequence gap");
    check(!handoff.apply_final_delta(11, [](std::uint64_t) { return false; }),
          "failed delta apply does not advance sequence");
    check(handoff.apply_final_delta(11, [&](std::uint64_t seq) {
        ++applied; return seq == 11;
    }), "apply first final delta");
    check(handoff.apply_final_delta(12, [&](std::uint64_t seq) {
        ++applied; return seq == 12;
    }), "apply second final delta");
    check(applied == 2 && handoff.last_delta_sequence() == 12, "contiguous delta cursor");
    check(!handoff.seal_final_delta(11), "reject incomplete final delta seal");
    check(handoff.seal_final_delta(12), "seal final delta");

    // Commit can be retried while target remains staged; activation can also be retried.
    check(handoff.commit_authority(), "commit authority");
    check(handoff.phase() == RegionHandoffPhase::AuthorityCommitted, "authority committed phase");
    auto lease = authority.lease({7});
    check(lease && lease->owner == ServerID{2} && lease->epoch == 2,
          "new owner fenced at next epoch");
    check(!handoff.abort([] { return true; }), "cannot roll back after authority fence");
    check(!handoff.activate_target([] { return false; }), "failed activation remains retryable");
    check(handoff.phase() == RegionHandoffPhase::AuthorityCommitted,
          "failed activation keeps committed phase");
    check(handoff.activate_target([] { return true; }), "retry target activation");
    check(handoff.activate_target([] { return false; }), "activation is idempotent after success");
    check(handoff.phase() == RegionHandoffPhase::Activated, "activated phase");

    // A second migration verifies abort before fencing.
    RegionStateTransferReceiver receiver2({1}, {2}, 2, limits);
    RegionHandoffCoordinator aborted(migration, receiver2);
    check(aborted.begin({7}, {2}, {1}, 2), "begin second handoff");
    check(aborted.abort([] { return true; }), "abort before authority fence");
    check(aborted.phase() == RegionHandoffPhase::Aborted, "aborted phase");
    lease = authority.lease({7});
    check(lease && lease->owner == ServerID{2} && lease->epoch == 2,
          "abort preserves current authority and epoch");
    check(migration.is_authority({7}, {2}, 2), "old target remains authoritative after abort");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region handoff coordinator tests: PASS\n";
    return failures ? 1 : 0;
}
