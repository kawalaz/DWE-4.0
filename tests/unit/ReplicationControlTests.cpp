#include "dwe/world/ReplicationControl.h"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <vector>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool value, const char* message) {
        if (!value) {
            std::cerr << "FAIL: " << message << '\n';
            ++failures;
        }
    };

    for (const auto kind : {ReplicationControlKind::Acknowledgement,
                            ReplicationControlKind::ResyncRequest}) {
        const ReplicationControlMessage input{kind, 0x100000002ULL};
        const auto wire = ReplicationControlCodec::encode(input);
        ReplicationControlMessage output;
        check(wire.size() == kReplicationControlWireSize, "control wire has fixed size");
        check(ReplicationControlCodec::decode(wire, output), "valid control message decodes");
        check(output.kind == input.kind && output.sequence == input.sequence,
              "control message round-trips 64-bit sequence");
    }

    for (const auto kind : {ReplicationControlKind::Acknowledgement,
                            ReplicationControlKind::ResyncRequest}) {
        const ReplicationControlMessage input{kind, 9, RegionID{71}, 4};
        const auto wire = ReplicationControlCodec::encode(input);
        ReplicationControlMessage output;
        check(wire.size() == kScopedReplicationControlWireSize,
              "scoped control wire includes region authority");
        check(ReplicationControlCodec::decode(wire, output),
              "scoped control message decodes");
        check(output.kind == input.kind && output.sequence == input.sequence &&
                  output.region == input.region &&
                  output.ownership_epoch == input.ownership_epoch,
              "scoped control preserves region and ownership epoch");
    }

    ReplicationControlMessage decoded;
    auto malformed = ReplicationControlCodec::encode(
        {ReplicationControlKind::Acknowledgement, 1});
    malformed.pop_back();
    check(!ReplicationControlCodec::decode(malformed, decoded), "truncated control rejected");
    malformed = ReplicationControlCodec::encode(
        {ReplicationControlKind::Acknowledgement, 1});
    malformed[0] ^= 0xff;
    check(!ReplicationControlCodec::decode(malformed, decoded), "wrong magic rejected");
    malformed = ReplicationControlCodec::encode(
        {ReplicationControlKind::Acknowledgement, 1});
    malformed[5] = 99;
    check(!ReplicationControlCodec::decode(malformed, decoded), "unknown control kind rejected");

    ReplicationAckTracker tracker;
    check(!tracker.add_client(ClientID{0}), "zero client id rejected");
    check(tracker.add_client(ClientID{7}), "client registered");
    check(tracker.snapshot_required(ClientID{7}), "new client requires snapshot");
    check(tracker.note_sent(ClientID{7}, 1, true), "snapshot recorded");
    check(!tracker.acknowledge(ClientID{7}, 2), "ack beyond sent sequence rejected");
    check(tracker.acknowledge(ClientID{7}, 1), "snapshot application acknowledged");

    const ReplicationControlMessage wrong_kind_resync{
        ReplicationControlKind::ResyncRequest, 1};
    check(!tracker.acknowledge(ClientID{7}, wrong_kind_resync),
          "ACK tracker rejects a resync request passed to acknowledge");
    check(tracker.last_acknowledged(ClientID{7}) == 1 &&
              !tracker.snapshot_required(ClientID{7}),
          "wrong-kind ACK input leaves delivery state unchanged");
    check(!tracker.snapshot_required(ClientID{7}), "snapshot requirement cleared after app ack");
    check(tracker.note_sent(ClientID{7}, 2, false), "delta recorded");
    check(tracker.acknowledge(ClientID{7}, 2), "delta acknowledged");
    check(tracker.last_acknowledged(ClientID{7}) == 2, "last application ack tracked");
    check(!tracker.note_sent(ClientID{7}, 2, false), "duplicate sent sequence rejected");
    check(!tracker.request_resync(ClientID{7}, 2), "stale resync request rejected");
    const ReplicationControlMessage wrong_kind_ack{
        ReplicationControlKind::Acknowledgement, 3};
    check(!tracker.request_resync(ClientID{7}, wrong_kind_ack),
          "ACK tracker rejects an acknowledgement passed to request_resync");
    check(!tracker.snapshot_required(ClientID{7}),
          "wrong-kind resync input does not force a replacement snapshot");
    check(tracker.request_resync(ClientID{7}, 3), "client can request next-sequence resync");
    check(tracker.snapshot_required(ClientID{7}), "resync request requires fresh snapshot");
    check(!tracker.snapshot_in_flight(ClientID{7}),
          "snapshot is not in flight before a replacement has been sent");
    check(tracker.note_sent(ClientID{7}, 3, true), "replacement snapshot recorded");
    check(tracker.snapshot_in_flight(ClientID{7}),
          "sent replacement snapshot remains in flight until application ACK");
    check(tracker.acknowledge(ClientID{7}, 2),
          "duplicate ACK for the previous delta remains idempotently acceptable");
    check(tracker.snapshot_required(ClientID{7}) &&
              tracker.snapshot_in_flight(ClientID{7}) &&
              tracker.last_acknowledged(ClientID{7}) == 2,
          "previous delta ACK cannot release the replacement snapshot");
    check(tracker.acknowledge(ClientID{7}, 3), "replacement snapshot acknowledged");
    check(!tracker.snapshot_required(ClientID{7}) &&
              !tracker.snapshot_in_flight(ClientID{7}),
          "replacement snapshot ACK clears in-flight recovery state");
    check(!tracker.request_resync(ClientID{999}, 1), "unknown client cannot request resync");

    const auto ack_wire = ReplicationControlCodec::encode(
        {ReplicationControlKind::Acknowledgement, 3});
    dwe::core::ChannelMessage control_message{123, dwe::core::ChannelId::Control, ack_wire};
    check(process_replication_control(tracker, ClientID{7}, control_message) ==
              ReplicationControlStatus::Acknowledged,
          "authenticated Control-channel application ACK is processed");
    control_message.channel = dwe::core::ChannelId::WorldSync;
    check(process_replication_control(tracker, ClientID{7}, control_message) ==
              ReplicationControlStatus::IgnoredWrongChannel,
          "replication control rejected outside Control channel");
    control_message.channel = dwe::core::ChannelId::Control;
    control_message.data.pop_back();
    check(process_replication_control(tracker, ClientID{7}, control_message) ==
              ReplicationControlStatus::Malformed,
          "malformed Control payload rejected");
    check(process_replication_control(tracker, ClientID{999}, control_message) ==
              ReplicationControlStatus::Malformed,
          "malformed payload is rejected before client lookup");
    control_message.data = ReplicationControlCodec::encode(
        {ReplicationControlKind::Acknowledgement, 3});
    check(process_replication_control(tracker, ClientID{999}, control_message) ==
              ReplicationControlStatus::Rejected,
          "unknown client application ACK rejected");
    control_message.data = ReplicationControlCodec::encode(
        {ReplicationControlKind::ResyncRequest, 4});
    check(process_replication_control(tracker, ClientID{7}, control_message) ==
              ReplicationControlStatus::ResyncRequested,
          "Control-channel resync request is processed");
    check(tracker.snapshot_required(ClientID{7}),
          "processed resync request marks client snapshot-required");

    ReplicationAckTracker epoch_tracker;
    check(epoch_tracker.add_client(ClientID{8}), "epoch-scoped client registered");
    check(epoch_tracker.set_scope(ClientID{8}, RegionID{71}, 1),
          "initial region authority scope installed");
    check(epoch_tracker.note_sent(ClientID{8}, 1, true),
          "epoch-1 snapshot recorded");
    const ReplicationControlMessage old_epoch_ack{
        ReplicationControlKind::Acknowledgement, 1, RegionID{71}, 1};
    check(epoch_tracker.acknowledge(ClientID{8}, old_epoch_ack),
          "matching epoch-1 snapshot ACK accepted");
    check(epoch_tracker.can_set_scope(ClientID{8}, RegionID{71}, 2),
          "successor authority epoch passes scope preflight");
    check(epoch_tracker.scope_matches(ClientID{8}, RegionID{71}, 1),
          "scope preflight does not mutate the current authority scope");
    check(epoch_tracker.set_scope(ClientID{8}, RegionID{71}, 2),
          "successor authority epoch installed");
    check(!epoch_tracker.can_set_scope(ClientID{8}, RegionID{71}, 1),
          "stale authority epoch fails scope preflight without mutation");
    check(epoch_tracker.scope_matches(ClientID{8}, RegionID{71}, 2),
          "failed stale scope preflight preserves the successor authority scope");
    check(!epoch_tracker.set_scope(ClientID{8}, RegionID{71}, 1),
          "replication authority scope cannot roll back to an older epoch");
    check(epoch_tracker.snapshot_required(ClientID{8}) &&
              epoch_tracker.highest_sent(ClientID{8}) == 0 &&
              epoch_tracker.last_acknowledged(ClientID{8}) == 0,
          "authority change resets delivery baseline and requires snapshot");
    check(epoch_tracker.note_sent(ClientID{8}, 1, true),
          "successor epoch may start a fresh local sequence baseline");
    check(!epoch_tracker.acknowledge(ClientID{8}, old_epoch_ack),
          "delayed ACK from prior ownership epoch is rejected");
    const ReplicationControlMessage current_epoch_ack{
        ReplicationControlKind::Acknowledgement, 1, RegionID{71}, 2};
    check(epoch_tracker.acknowledge(ClientID{8}, current_epoch_ack),
          "successor epoch snapshot ACK is accepted");
    check(!epoch_tracker.snapshot_required(ClientID{8}),
          "only successor epoch ACK clears snapshot requirement");
    const ReplicationControlMessage stale_resync{
        ReplicationControlKind::ResyncRequest, 2, RegionID{71}, 1};
    check(!epoch_tracker.request_resync(ClientID{8}, stale_resync),
          "delayed resync request from prior epoch is rejected");
    check(epoch_tracker.request_resync(ClientID{8}, 2),
          "internal resync request inherits the current region authority scope");
    check(epoch_tracker.snapshot_required(ClientID{8}),
          "scoped internal resync request requires a replacement snapshot");

    ReplicationAckTracker region_move_tracker;
    check(region_move_tracker.add_client(ClientID{9}),
          "region-move client registered");
    check(region_move_tracker.set_scope(ClientID{9}, RegionID{71}, 8),
          "source region scope installed");
    check(region_move_tracker.note_sent(ClientID{9}, 1, true),
          "source region snapshot recorded");
    const ReplicationControlMessage source_region_ack{
        ReplicationControlKind::Acknowledgement, 1, RegionID{71}, 8};
    check(region_move_tracker.acknowledge(ClientID{9}, source_region_ack),
          "source region snapshot ACK accepted");
    check(region_move_tracker.set_scope(ClientID{9}, RegionID{72}, 1),
          "client can move to another region with its independent epoch");
    check(region_move_tracker.scope_matches(ClientID{9}, RegionID{72}, 1) &&
              !region_move_tracker.scope_matches(ClientID{9}, RegionID{71}, 8),
          "region move replaces the complete authority scope");
    check(region_move_tracker.snapshot_required(ClientID{9}) &&
              region_move_tracker.highest_sent(ClientID{9}) == 0 &&
              region_move_tracker.last_acknowledged(ClientID{9}) == 0,
          "region move resets delivery state and requires a fresh snapshot");
    check(!region_move_tracker.acknowledge(ClientID{9}, source_region_ack),
          "delayed ACK from the previous region is rejected after migration");
    check(region_move_tracker.note_sent(ClientID{9}, 1, true),
          "destination region starts a fresh local delivery baseline");
    const ReplicationControlMessage destination_region_ack{
        ReplicationControlKind::Acknowledgement, 1, RegionID{72}, 1};
    check(region_move_tracker.acknowledge(ClientID{9}, destination_region_ack),
          "destination region snapshot ACK accepted");

    check(tracker.remove_client(ClientID{7}), "client removed");
    check(tracker.snapshot_required(ClientID{7}), "removed client is treated as unknown");

    if (failures != 0) {
        std::cerr << failures << " failure(s)\n";
        return EXIT_FAILURE;
    }
    std::cout << "Replication control tests: PASS\n";
    return EXIT_SUCCESS;
}
