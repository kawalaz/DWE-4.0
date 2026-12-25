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

    // Control router binds each queued message to the exact coordinator and endpoint role.
    RegionAuthority control_authority;
    WorldRegionDirectory control_directory;
    RegionMigrationCoordinator control_migration(control_authority, control_directory);
    check(control_directory.register_server({1}) &&
          control_directory.register_server({2}) &&
          control_migration.assign_region({8}, {1}),
          "prepare isolated coordinator for control routing");
    RegionStateTransferReceiver control_receiver({2}, {1}, 1);
    RegionHandoffCoordinator control_coordinator(control_migration, control_receiver);
    check(control_coordinator.begin({8}, {1}, {2}, 5),
          "begin isolated coordinator for control routing");
    RegionHandoffControlMessageRegistry control_registry({2});
    RegionHandoffControlMessageRegistry bounded_control_registry({2}, 1);
    check(bounded_control_registry.register_transfer(71, {1}, 9191, control_coordinator,
          RegionHandoffRemoteRole::Source), "register first entry in bounded control registry");
    check(!bounded_control_registry.register_transfer(71, {1}, 9192, control_coordinator,
          RegionHandoffRemoteRole::Source) && bounded_control_registry.size() == 1,
          "reject registration when control registry capacity is exhausted");
    check(bounded_control_registry.unregister_transfer(71, 9191) &&
          !bounded_control_registry.unregister_transfer(71, 9191),
          "unregister one transfer idempotently");
    check(bounded_control_registry.register_transfer(71, {1}, 9192, control_coordinator,
          RegionHandoffRemoteRole::Source), "released registry capacity can be reused");
    check(control_registry.register_transfer(71, {1}, 9101, control_coordinator,
          RegionHandoffRemoteRole::Source),
          "register inbound control route from authenticated source");
    int ack_calls = 0, nack_calls = 0, status_calls = 0, abort_calls = 0;
    RegionHandoffControlMessageRegistry::Handlers control_handlers;
    control_handlers.ack = [&](RegionHandoffCoordinator& routed, RegionHandoffRemoteRole role,
        const RegionHandoffControlMessage&, const RegionHandoffSequenceReason& payload) {
        ++ack_calls;
        return &routed == &control_coordinator && role == RegionHandoffRemoteRole::Source &&
               payload.sequence == 42 && payload.reason == 3;
    };
    control_handlers.nack = [&](RegionHandoffCoordinator&, RegionHandoffRemoteRole role,
        const RegionHandoffControlMessage&, const RegionHandoffSequenceReason&) {
        ++nack_calls; return role == RegionHandoffRemoteRole::Source;
    };
    control_handlers.status = [&](RegionHandoffCoordinator&, RegionHandoffRemoteRole role,
        const RegionHandoffControlMessage&, const RegionHandoffStatusPayload& payload) {
        ++status_calls; return role == RegionHandoffRemoteRole::Source &&
            payload.phase == 4 && payload.last_sequence == 43;
    };
    control_handlers.abort = [&](RegionHandoffCoordinator&, RegionHandoffRemoteRole role,
        const RegionHandoffControlMessage&, const RegionHandoffAbortPayload& payload) {
        ++abort_calls; return role == RegionHandoffRemoteRole::Source && payload.reason == 2;
    };
    RegionHandoffControlMessage control_event;
    control_event.session = 71;
    control_event.peer = {1};
    control_event.message.kind = RegionHandoffMessageKind::Ack;
    control_event.message.transfer_id = 9101;
    control_event.message.sender = {1};
    control_event.message.target = {2};
    control_event.message.region = {8};
    control_event.message.source_epoch = 5;
    control_event.message.message_sequence = 1;
    control_event.message.payload =
        RegionHandoffControlPayloadCodec::encode_sequence_reason(42, 3);
    auto rejecting_handlers = control_handlers;
    rejecting_handlers.ack = [](RegionHandoffCoordinator&, RegionHandoffRemoteRole,
        const RegionHandoffControlMessage&, const RegionHandoffSequenceReason&) { return false; };
    check(control_registry.dispatch(control_event, rejecting_handlers) ==
          RegionHandoffControlRouteResult::Rejected && ack_calls == 0,
          "rejected ACK does not advance replay cursor");
    check(control_registry.dispatch(control_event, control_handlers) ==
          RegionHandoffControlRouteResult::Dispatched && ack_calls == 1,
          "route ACK with decoded sequence/reason to registered coordinator");
    check(control_registry.dispatch(control_event, control_handlers) ==
          RegionHandoffControlRouteResult::Replay && ack_calls == 1,
          "reject duplicate ACK after successful dispatch");
    auto forged_event = control_event;
    forged_event.peer = {99};
    check(control_registry.dispatch(forged_event, control_handlers) ==
          RegionHandoffControlRouteResult::IdentityMismatch && ack_calls == 1,
          "reject control event whose authenticated peer differs from registration");
    forged_event = control_event;
    forged_event.message.source_epoch = 2;
    check(control_registry.dispatch(forged_event, control_handlers) ==
          RegionHandoffControlRouteResult::IdentityMismatch,
          "reject control message with stale or mismatched source epoch");
    control_event.message.message_sequence = 2;
    control_event.message.kind = RegionHandoffMessageKind::Nack;
    control_event.message.payload =
        RegionHandoffControlPayloadCodec::encode_sequence_reason(41, 1);
    check(control_registry.dispatch(control_event, control_handlers) ==
          RegionHandoffControlRouteResult::Dispatched && nack_calls == 1,
          "route NACK through its separate host-defined handler");
    control_event.message.message_sequence = 3;
    control_event.message.kind = RegionHandoffMessageKind::Status;
    control_event.message.payload =
        RegionHandoffControlPayloadCodec::encode_status(4, 43);
    check(control_registry.dispatch(control_event, control_handlers) ==
          RegionHandoffControlRouteResult::Dispatched && status_calls == 1,
          "route STATUS with typed phase and sequence fields");
    control_event.message.message_sequence = 4;
    control_event.message.kind = RegionHandoffMessageKind::Abort;
    control_event.message.payload = RegionHandoffControlPayloadCodec::encode_abort(2);
    check(control_registry.dispatch(control_event, control_handlers) ==
          RegionHandoffControlRouteResult::Dispatched && abort_calls == 1 &&
          control_coordinator.phase() == RegionHandoffPhase::Preparing,
          "route ABORT without applying an unsafe implicit coordinator transition");
    control_event.message.message_sequence = 5;
    control_event.message.payload = {8};
    check(control_registry.dispatch(control_event, control_handlers) ==
          RegionHandoffControlRouteResult::InvalidPayload && abort_calls == 1,
          "reject malformed ABORT reason before host callback");
    check(control_registry.unregister_coordinator(control_coordinator) == 1 &&
          control_registry.size() == 0,
          "control router unregisters non-owning coordinator entry");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region handoff world-thread registry tests: PASS\n";
    return failures ? 1 : 0;
}
