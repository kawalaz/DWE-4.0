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

    std::vector<RegionHandoffInterruption> failed_interruptions;
    RegionHandoffWorldThreadBridge failing_handler(
        [](RegionHandoffWorldThreadBridge::WorkItem work) {
            work(); return true;
        },
        [](const RegionHandoffInterruption&) { throw std::runtime_error("abort handler failed"); },
        [&](const RegionHandoffInterruption& event) { failed_interruptions.push_back(event); });
    failing_handler.callback()(74, {12}, 9004, {9}, 14,
                               RegionHandoffInterruptionReason::TimedOut);
    check(failing_handler.rejected_enqueues() == 0 &&
          failing_handler.handler_failures() == 1 && failed_interruptions.size() == 1 &&
          failed_interruptions.front().transfer_id == 9004 &&
          failing_handler.failure_notification_failures() == 0,
          "interruption handler failures are surfaced with the original transfer identity");


    // Control messages must cross to the serialized world thread as immutable work.
    std::deque<RegionHandoffControlMessageWorldThreadBridge::WorkItem> control_queue;
    std::vector<RegionHandoffControlMessage> control_handled;
    RegionHandoffControlMessageWorldThreadBridge control_bridge(
        [&](RegionHandoffControlMessageWorldThreadBridge::WorkItem work) {
            control_queue.push_back(std::move(work));
            return true;
        },
        [&](const RegionHandoffControlMessage& event) { control_handled.push_back(event); });
    RegionHandoffWireMessage control_message;
    control_message.kind = RegionHandoffMessageKind::Status;
    control_message.transfer_id = 9010;
    control_message.sender = {10};
    control_message.target = {20};
    control_message.region = {7};
    control_message.source_epoch = 12;
    control_message.message_sequence = 4;
    control_message.payload = {3, 0, 0, 0, 0, 0, 0, 0, 4};

    RegionHandoffFailureQuarantine quarantine(2);
    const RegionHandoffInterruption quarantined_interruption{
        88, {10}, 9100, {7}, 12, RegionHandoffInterruptionReason::TimedOut};
    check(quarantine.record(quarantined_interruption) == RegionHandoffQuarantineResult::Stored,
          "quarantine stores a failed interruption");
    check(quarantine.record(quarantined_interruption) == RegionHandoffQuarantineResult::Duplicate &&
          quarantine.size() == 1,
          "quarantine deduplicates interruption by session and transfer identity");
    RegionHandoffControlMessage quarantined_control{89, {10}, control_message};
    check(quarantine.record(quarantined_control) == RegionHandoffQuarantineResult::Stored,
          "quarantine stores a failed control message");
    check(quarantine.record(quarantined_control) == RegionHandoffQuarantineResult::Duplicate,
          "quarantine deduplicates control message by session, transfer, kind and sequence");
    auto distinct_control = quarantined_control;
    distinct_control.message.message_sequence = 5;
    check(quarantine.record(distinct_control) == RegionHandoffQuarantineResult::Full &&
          quarantine.size() == 2 && quarantine.dropped() == 1,
          "quarantine enforces capacity and exposes overflow without eviction");
    check(quarantine.front() != nullptr && quarantine.discard_front() &&
          quarantine.size() == 1,
          "host can inspect and explicitly discard a reconciled quarantine record");
    check(quarantine.record(distinct_control) == RegionHandoffQuarantineResult::Stored,
          "quarantine accepts new records after explicit reconciliation and removal");
    const auto dispatch_control = control_bridge.callback();
    check(dispatch_control(74, {10}, control_message),
          "control callback accepts message after asynchronous queue admission");
    check(control_queue.size() == 1 && control_handled.empty(),
          "control message is not handled inline on dispatcher consumer");
    if (!control_queue.empty()) {
        auto work = std::move(control_queue.front());
        control_queue.pop_front();
        work();
    }
    check(control_handled.size() == 1,
          "world-thread drain invokes control-message handler exactly once");
    if (!control_handled.empty()) {
        const auto& event = control_handled.front();
        check(event.session == 74 && event.peer == ServerID{10} &&
              event.message.kind == RegionHandoffMessageKind::Status &&
              event.message.transfer_id == 9010 &&
              event.message.region == RegionID{7} &&
              event.message.source_epoch == 12 &&
              event.message.message_sequence == 4 &&
              event.message.payload == control_message.payload,
              "queued control event preserves authenticated identity and full wire payload");
    }
    check(control_bridge.rejected_enqueues() == 0,
          "accepted control queue admission is not counted as rejected");

    RegionHandoffControlMessageWorldThreadBridge control_rejecting(
        [](RegionHandoffControlMessageWorldThreadBridge::WorkItem) { return false; },
        [](const RegionHandoffControlMessage&) {});
    check(!control_rejecting.callback()(75, {11}, control_message) &&
          control_rejecting.rejected_enqueues() == 1,
          "control callback rejects dispatcher admission when world queue is full");

    RegionHandoffControlMessageWorldThreadBridge control_throwing(
        [](RegionHandoffControlMessageWorldThreadBridge::WorkItem) -> bool {
            throw std::runtime_error("world queue unavailable");
        },
        [](const RegionHandoffControlMessage&) {});
    check(!control_throwing.callback()(76, {12}, control_message) &&
          control_throwing.rejected_enqueues() == 1,
          "control queue exceptions are contained and counted");

    std::vector<RegionHandoffControlMessage> failed_control_messages;
    RegionHandoffControlMessageWorldThreadBridge control_failing_handler(
        [](RegionHandoffControlMessageWorldThreadBridge::WorkItem work) {
            work(); return true;
        },
        [](const RegionHandoffControlMessage&) { throw std::runtime_error("control handler failed"); },
        [&](const RegionHandoffControlMessage& event) { failed_control_messages.push_back(event); });
    check(control_failing_handler.callback()(77, {12}, control_message) &&
          control_failing_handler.rejected_enqueues() == 0 &&
          control_failing_handler.handler_failures() == 1 &&
          failed_control_messages.size() == 1 &&
          failed_control_messages.front().session == 77 &&
          failed_control_messages.front().message.message_sequence == 4 &&
          control_failing_handler.failure_notification_failures() == 0,
          "control handler failures are surfaced with the original message identity");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region handoff world-thread bridge tests: PASS\n";
    return failures ? 1 : 0;
}
