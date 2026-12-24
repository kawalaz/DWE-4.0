#include "dwe/world/ReplicationClientReceiver.h"
#include "dwe/world/RegionReplicationClientReceiver.h"

#include <iostream>
#include <vector>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool value, const char* message) {
        if (!value) {
            std::cerr << "FAIL " << message << '\n';
            ++failures;
        }
    };

    ReplicationClientReceiver receiver(42);
    ReplicationBatch snapshot;
    snapshot.kind = ReplicationKind::Snapshot;
    snapshot.sequence = 1;
    for (std::uint64_t id = 1; id <= 180; ++id) {
        ReplicatedEntity entity;
        entity.id = {id};
        entity.type = EntityType::Actor;
        entity.state.position = {double(id), -2.5, 3.75};
        entity.state.revision = 1;
        snapshot.entities.push_back(entity);
    }
    const auto chunks = BinaryReplicationCodec::encode(snapshot);
    check(chunks.size() > 1, "snapshot is fragmented");

    dwe::core::ChannelMessage message;
    message.session_id = 42;
    message.channel = dwe::core::ChannelId::Input;
    message.data = chunks.front();
    check(receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              ReplicationReceiveStatus::IgnoredWrongChannel,
          "non-WorldSync channel ignored");

    message.session_id = 99;
    check(receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              ReplicationReceiveStatus::IgnoredWrongSession,
          "message from another session is rejected");
    message.session_id = 42;
    message.channel = dwe::core::ChannelId::WorldSync;
    check(receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              ReplicationReceiveStatus::PendingOrRejected,
          "first chunk waits for complete snapshot");
    check(receiver.pending_batches() == 1, "incomplete snapshot retained");

    // Expiring an incomplete fragmented batch must notify the caller to request recovery.
    const auto assembly_start = std::chrono::steady_clock::time_point{};
    ReplicationClientReceiver expiring_receiver(43, 8, 2u << 20,
                                                std::chrono::milliseconds(10));
    message.session_id = 43;
    message.data = chunks.front();
    check(expiring_receiver.accept(message, [](const ReplicationBatch&) { return true; },
                                   assembly_start) == ReplicationReceiveStatus::PendingOrRejected,
          "timeout fixture buffers first snapshot fragment");
    check(expiring_receiver.pending_batches() == 1,
          "timeout fixture retains incomplete snapshot fragment");
    expiring_receiver.expire(assembly_start + std::chrono::milliseconds(11));
    check(expiring_receiver.pending_batches() == 0,
          "expired incomplete snapshot releases assembler state");
    const auto expired_resync = expiring_receiver.take_resync_request();
    check(expired_resync && expired_resync->kind == ReplicationControlKind::ResyncRequest &&
              expired_resync->sequence == 1,
          "expired incomplete snapshot emits a resync request");
    // Conflicting duplicate fragments invalidate an in-progress batch and must trigger recovery.
    ReplicationClientReceiver conflicting_receiver(44);
    message.session_id = 44;
    message.data = chunks.front();
    check(conflicting_receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              ReplicationReceiveStatus::PendingOrRejected && conflicting_receiver.pending_batches() == 1,
          "conflict fixture buffers the first snapshot fragment");
    auto conflicting_fragment = chunks.front();
    conflicting_fragment.back() ^= 1;
    ReplicationBatch conflicting_decoded;
    check(BinaryReplicationCodec::decode(conflicting_fragment, conflicting_decoded),
          "conflicting duplicate remains a structurally valid fragment");
    message.data = conflicting_fragment;
    check(conflicting_receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              ReplicationReceiveStatus::PendingOrRejected && conflicting_receiver.pending_batches() == 0,
          "conflicting duplicate invalidates the pending snapshot");
    const auto conflict_resync = conflicting_receiver.take_resync_request();
    check(conflict_resync && conflict_resync->kind == ReplicationControlKind::ResyncRequest &&
              conflict_resync->sequence == 1,
          "invalidated snapshot fragment emits a resync request");
    message.session_id = 42;

    std::size_t applied_entities = 0;
    bool reject_once = true;
    for (std::size_t i = chunks.size(); i > 1; --i) {
        message.data = chunks[i - 1];
        const auto status = receiver.accept(message, [&](const ReplicationBatch& batch) {
            applied_entities = batch.entities.size();
            if (reject_once) {
                reject_once = false;
                return false;
            }
            return true;
        });
        if (i == 2) {
            check(status == ReplicationReceiveStatus::ApplyFailed,
                  "failed application does not advance receiver sequence");
        }
    }
    check(receiver.last_applied_sequence() == 0, "failed application keeps sequence unchanged");
    check(receiver.pending_batches() == 0, "completed batch releases assembler memory");

    // Replaying the same complete batch is safe after an application failure.
    ReplicationReceiveStatus final_status = ReplicationReceiveStatus::PendingOrRejected;
    for (const auto& chunk : chunks) {
        message.data = chunk;
        final_status = receiver.accept(message, [&](const ReplicationBatch& batch) {
            applied_entities = batch.entities.size();
            return true;
        });
    }
    check(final_status == ReplicationReceiveStatus::Applied, "replayed snapshot applies");
    check(applied_entities == snapshot.entities.size(), "callback receives complete snapshot");
    check(receiver.initialized() && receiver.last_applied_sequence() == 1,
          "snapshot initializes receiver");
    const auto snapshot_ack = receiver.acknowledgement();
    check(snapshot_ack && snapshot_ack->kind == ReplicationControlKind::Acknowledgement &&
          snapshot_ack->sequence == 1, "receiver exposes application ACK after snapshot apply");

    message.data = chunks.front();
    check(receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              ReplicationReceiveStatus::PendingOrRejected,
          "already applied sequence is rejected");

    ReplicationBatch delta;
    delta.kind = ReplicationKind::Delta;
    delta.sequence = 2;
    delta.despawns.push_back({1});
    const auto delta_chunks = BinaryReplicationCodec::encode(delta);
    message.data = delta_chunks.front();
    check(receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              ReplicationReceiveStatus::Applied,
          "next delta applies");
    check(receiver.last_applied_sequence() == 2, "delta advances sequence");

    ReplicationBatch skipped_delta;
    skipped_delta.kind = ReplicationKind::Delta;
    skipped_delta.sequence = 4;
    skipped_delta.despawns.push_back({2});
    const auto skipped_wire = BinaryReplicationCodec::encode(skipped_delta);
    message.data = skipped_wire.front();
    check(receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              ReplicationReceiveStatus::PendingOrRejected,
          "delta sequence gap requires resynchronization");
    check(receiver.last_applied_sequence() == 2, "sequence gap does not advance state");
    const auto resync = receiver.take_resync_request();
    check(resync && resync->kind == ReplicationControlKind::ResyncRequest &&
          resync->sequence == 3, "sequence gap requests next expected snapshot sequence");
    check(!receiver.take_resync_request(), "resync request is emitted only once");

    // A replacement snapshot establishes a new baseline within the same ownership epoch.
    ReplicationBatch replacement_snapshot;
    replacement_snapshot.kind = ReplicationKind::Snapshot;
    replacement_snapshot.sequence = 5;
    const auto replacement_wire = BinaryReplicationCodec::encode(replacement_snapshot);
    message.data = replacement_wire.front();
    check(receiver.accept(message, [](const ReplicationBatch& batch) {
              return batch.kind == ReplicationKind::Snapshot && batch.sequence == 5;
          }) == ReplicationReceiveStatus::Applied,
          "fresh snapshot restores receiver after a sequence gap");
    check(receiver.last_applied_sequence() == 5,
          "replacement snapshot advances the applied sequence baseline");

    ReplicationBatch stale_delta;
    stale_delta.kind = ReplicationKind::Delta;
    stale_delta.sequence = 3;
    const auto stale_delta_wire = BinaryReplicationCodec::encode(stale_delta);
    message.data = stale_delta_wire.front();
    check(receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              ReplicationReceiveStatus::PendingOrRejected,
          "delayed pre-resync delta is rejected after replacement snapshot");
    check(receiver.last_applied_sequence() == 5,
          "stale pre-resync delta cannot roll back the receiver baseline");

    ReplicationBatch post_resync_delta;
    post_resync_delta.kind = ReplicationKind::Delta;
    post_resync_delta.sequence = 6;
    const auto post_resync_wire = BinaryReplicationCodec::encode(post_resync_delta);
    message.data = post_resync_wire.front();
    check(receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              ReplicationReceiveStatus::Applied,
          "next contiguous delta applies after replacement snapshot");
    check(receiver.last_applied_sequence() == 6,
          "receiver resumes contiguous sequence after resynchronization");

    ReplicationBatch premature_delta;
    premature_delta.kind = ReplicationKind::Delta;
    premature_delta.sequence = 1;
    const auto premature_wire = BinaryReplicationCodec::encode(premature_delta);
    ReplicationClientReceiver uninitialized(42);
    message.data = premature_wire.front();
    check(uninitialized.accept(message, [](const ReplicationBatch&) { return true; }) ==
              ReplicationReceiveStatus::PendingOrRejected,
          "delta cannot initialize an empty receiver");


    // Region envelope validation must happen before the ordinary DWRP assembler.
    RegionReplicationClientReceiver region_receiver(42, RegionID{7}, 11);
    ReplicationBatch region_snapshot;
    region_snapshot.kind = ReplicationKind::Snapshot;
    region_snapshot.sequence = 1;
    ReplicatedEntity region_entity;
    region_entity.id = {700};
    region_entity.type = EntityType::Actor;
    region_entity.state.revision = 1;
    region_snapshot.entities.push_back(region_entity);
    const auto region_chunks = BinaryReplicationCodec::encode(region_snapshot);
    std::vector<std::uint8_t> region_wire;
    check(RegionReplicationEnvelopeCodec::encode(RegionID{7}, 10, region_chunks.front(), region_wire),
          "old epoch envelope encodes");
    message.session_id = 42;
    message.channel = dwe::core::ChannelId::WorldSync;
    message.data = region_wire;
    check(region_receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              RegionReplicationReceiveStatus::RejectedRegionOrEpoch,
          "stale ownership epoch rejected");
    check(region_receiver.pending_batches() == 0,
          "stale envelope never reaches the chunk assembler");
    check(RegionReplicationEnvelopeCodec::encode(RegionID{8}, 11, region_chunks.front(), region_wire),
          "wrong region envelope encodes");
    message.data = region_wire;
    check(region_receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              RegionReplicationReceiveStatus::RejectedRegionOrEpoch,
          "wrong region rejected");
    check(RegionReplicationEnvelopeCodec::encode(RegionID{7}, 11, region_chunks.front(), region_wire),
          "current region epoch envelope encodes");
    message.data = region_wire;
    check(region_receiver.accept(message, [](const ReplicationBatch& batch) {
              return batch.sequence == 1 && batch.entities.size() == 1;
          }) == RegionReplicationReceiveStatus::Applied,
          "current region epoch snapshot applies");
    check(region_receiver.last_applied_sequence() == 1,
          "region receiver tracks applied sequence");
    const auto region_ack = region_receiver.acknowledgement();
    check(region_ack && region_ack->sequence == 1,
          "region receiver exposes application acknowledgement");

    // A transfer changes the expected epoch and clears incomplete chunks and sequence state.
    ReplicationBatch fragmented_region_snapshot;
    fragmented_region_snapshot.kind = ReplicationKind::Snapshot;
    fragmented_region_snapshot.sequence = 2;
    for (std::uint64_t id = 1; id <= 180; ++id) {
        ReplicatedEntity entity;
        entity.id = {1000 + id};
        entity.type = EntityType::Actor;
        entity.state.revision = 1;
        entity.state.position = {double(id), 0, 0};
        fragmented_region_snapshot.entities.push_back(entity);
    }
    const auto fragmented_region_chunks = BinaryReplicationCodec::encode(
        fragmented_region_snapshot,
        dwe::core::kMaxChannelDataSize - kRegionReplicationEnvelopeHeaderSize);
    check(fragmented_region_chunks.size() > 1, "region snapshot is fragmented");
    check(RegionReplicationEnvelopeCodec::encode(RegionID{7}, 11,
              fragmented_region_chunks.front(), region_wire),
          "current epoch fragment envelope encodes");
    message.data = region_wire;
    check(region_receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              RegionReplicationReceiveStatus::PendingOrRejected,
          "current epoch fragment is buffered");
    check(region_receiver.pending_batches() == 1, "current epoch fragment occupies assembler");
    check(region_receiver.update_authority(RegionID{7}, 12),
          "receiver accepts a newer ownership epoch");
    check(region_receiver.pending_batches() == 0 && region_receiver.pending_bytes() == 0,
          "epoch change clears buffered old-owner fragments");
    check(region_receiver.last_applied_sequence() == 0 && !region_receiver.initialized(),
          "epoch change resets old replication baseline");
    check(region_receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              RegionReplicationReceiveStatus::RejectedRegionOrEpoch,
          "queued old-owner packet rejected after epoch change");
    check(RegionReplicationEnvelopeCodec::encode(RegionID{7}, 12,
              region_chunks.front(), region_wire),
          "new epoch envelope encodes");
    message.data = region_wire;
    check(region_receiver.accept(message, [](const ReplicationBatch&) { return true; }) ==
              RegionReplicationReceiveStatus::Applied,
          "new owner snapshot initializes receiver");

    if (failures) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "Replication client receiver tests: PASS\n";
    return 0;
}
