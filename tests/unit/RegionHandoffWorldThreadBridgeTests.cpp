#include "dwe/world/RegionHandoffWorldThreadBridge.h"

#include <deque>
#include <iostream>
#include <stdexcept>
#include <vector>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    std::deque<RegionHandoffWorldThreadBridge::WorkItem> world_queue;
    std::vector<RegionHandoffInterruption> handled;
    RegionHandoffWorldThreadBridge bridge(
        [&](RegionHandoffWorldThreadBridge::WorkItem work) {
            world_queue.push_back(std::move(work));
            return true;
        },
        [&](const RegionHandoffInterruption& interruption) {
            handled.push_back(interruption);
        });

    const auto notify = bridge.callback();
    notify(71, {10}, 9001, {7}, 12,
           RegionHandoffInterruptionReason::TimedOut);
    check(world_queue.size() == 1 && handled.empty(),
          "interruption is queued and does not mutate world state inline");
    if (!world_queue.empty()) {
        auto work = std::move(world_queue.front());
        world_queue.pop_front();
        work();
    }
    check(handled.size() == 1, "world-thread drain invokes abort handler once");
    if (!handled.empty()) {
        const auto& item = handled.front();
        check(item.session == 71 && item.peer == ServerID{10} &&
              item.transfer_id == 9001 && item.region == RegionID{7} &&
              item.source_epoch == 12 &&
              item.reason == RegionHandoffInterruptionReason::TimedOut,
              "queued immutable event preserves the complete transfer identity");
    }
    check(bridge.rejected_enqueues() == 0, "successful queue admission is not counted as rejected");

    RegionHandoffWorldThreadBridge rejecting(
        [](RegionHandoffWorldThreadBridge::WorkItem) { return false; },
        [](const RegionHandoffInterruption&) {});
    rejecting.callback()(72, {11}, 9002, {8}, 13,
                         RegionHandoffInterruptionReason::PeerUnavailable);
    check(rejecting.rejected_enqueues() == 1,
          "bounded queue rejection is observable without throwing into dispatcher");

    RegionHandoffWorldThreadBridge throwing(
        [](RegionHandoffWorldThreadBridge::WorkItem) -> bool {
            throw std::runtime_error("queue unavailable");
        },
        [](const RegionHandoffInterruption&) {});
    throwing.callback()(73, {12}, 9003, {9}, 14,
                        RegionHandoffInterruptionReason::TimedOut);
    check(throwing.rejected_enqueues() == 1,
          "queue admission exceptions are contained and counted");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region handoff world-thread bridge tests: PASS\n";
    return failures ? 1 : 0;
}
