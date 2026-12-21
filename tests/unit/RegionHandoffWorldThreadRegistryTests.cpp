#include "dwe/world/RegionHandoffWorldThreadRegistry.h"
#include <deque>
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
    check(migration.assign_region({7}, {1}), "assign region");
    RegionStateTransferReceiver receiver({2}, {1}, 1);
    RegionHandoffCoordinator coordinator(migration, receiver);
    check(coordinator.begin({7}, {1}, {2}, 1), "begin coordinator");
    int unfreeze_attempts = 0;
    RegionHandoffWorldThreadRegistry registry;
    check(registry.register_transfer(71, {1}, 9001, coordinator, [&] {
        ++unfreeze_attempts; return unfreeze_attempts > 1;
    }), "register transfer");
    check(!registry.register_transfer(71, {1}, 9001, coordinator, [] { return true; }),
          "reject duplicate key");
    check(registry.register_transfer(71, {2}, 9002, coordinator, [] { return true; },
          RegionHandoffRemoteRole::Target), "accept authenticated remote target for outbound handoff");
    check(!registry.register_transfer(71, {99}, 9003, coordinator, [] { return true; },
          RegionHandoffRemoteRole::Target), "reject peer that is neither selected endpoint");
    check(registry.unregister_coordinator(coordinator) == 1 && registry.size() == 0,
          "unregister coordinator removes all non-owning entries before destruction");
    check(registry.register_transfer(71, {1}, 9001, coordinator, [&] {
        ++unfreeze_attempts; return unfreeze_attempts > 1;
    }), "register transfer after coordinator cleanup");
    std::deque<RegionHandoffWorldThreadBridge::WorkItem> world_queue;
    RegionHandoffWorldThreadBridge bridge(
        [&](RegionHandoffWorldThreadBridge::WorkItem work) {
            world_queue.push_back(std::move(work)); return true;
        },
        [&](const RegionHandoffInterruption& interruption) {
            const auto result = registry.handle(interruption);
            const auto expected = interruption.peer == ServerID{99}
                ? RegionHandoffInterruptionHandleResult::IdentityMismatch
                : RegionHandoffInterruptionHandleResult::RetryPending;
            check(result == expected, "registry validates identity and retains retryable abort");
        });
    const auto callback = bridge.callback();
    callback(71, {99}, 9001, {7}, 1, RegionHandoffInterruptionReason::TimedOut);
    check(world_queue.size() == 1 && coordinator.phase() == RegionHandoffPhase::Preparing,
          "callback only queues world-thread work");
    while (!world_queue.empty()) {
        auto work = std::move(world_queue.front()); world_queue.pop_front(); work();
    }
    check(coordinator.phase() == RegionHandoffPhase::Preparing && registry.size() == 1,
          "mismatched peer cannot abort coordinator");
    callback(71, {1}, 9001, {7}, 1, RegionHandoffInterruptionReason::TimedOut);
    while (!world_queue.empty()) {
        auto work = std::move(world_queue.front()); world_queue.pop_front(); work();
    }
    check(coordinator.phase() == RegionHandoffPhase::AbortPendingRelease &&
          registry.size() == 1 && unfreeze_attempts == 1, "failed unfreeze retained for retry");
    check(registry.retry_pending_aborts() == 1, "maintenance retries source release");
    check(coordinator.phase() == RegionHandoffPhase::Aborted &&
          registry.size() == 0 && unfreeze_attempts == 2, "retry completes abort and removes entry");
    check(registry.handle({71, {1}, 9001, {7}, 1,
          RegionHandoffInterruptionReason::PeerUnavailable}) ==
          RegionHandoffInterruptionHandleResult::UnknownTransfer,
          "late duplicate interruption is harmless");
    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region handoff world-thread registry tests: PASS\n";
    return failures ? 1 : 0;
}
