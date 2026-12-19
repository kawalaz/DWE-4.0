#include "dwe/world/ReplicationClientReceiver.h"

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

    ReplicationBatch premature_delta;
    premature_delta.kind = ReplicationKind::Delta;
    premature_delta.sequence = 1;
    const auto premature_wire = BinaryReplicationCodec::encode(premature_delta);
    ReplicationClientReceiver uninitialized(42);
    message.data = premature_wire.front();
    check(uninitialized.accept(message, [](const ReplicationBatch&) { return true; }) ==
              ReplicationReceiveStatus::PendingOrRejected,
          "delta cannot initialize an empty receiver");

    if (failures) {
        std::cerr << failures << " failure(s)\n";
        return 1;
    }
    std::cout << "Replication client receiver tests: PASS\n";
    return 0;
}
