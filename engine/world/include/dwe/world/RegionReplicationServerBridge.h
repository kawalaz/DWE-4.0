#pragma once

#include "dwe/world/RegionReplicationEnvelope.h"
#include "dwe/world/RegionAuthorityUpdate.h"
#include "dwe/world/RegionRoutingAdmissionGate.h"
#include "dwe/world/ReplicationServerBridge.h"

namespace dwe::world {

struct RegionReplicationPublishResult {
    bool authorized{false};
    ReplicationBatch batch{};
    ReplicationSendResult send{};

    bool complete() const noexcept {
        return authorized && send.complete();
    }
};

// Build and admit one region's DWRP batch only while this server still owns the
// exact lease epoch. Each queued chunk is wrapped in DWRE so receivers/forwarders
// can reject data from an obsolete owner after a region transfer. The
// ReplicationManager must be dedicated to this region.
inline RegionReplicationPublishResult queue_region_replication_batch(
    const RegionRoutingAdmissionGate& gate,
    RegionID region,
    ServerID local_server,
    std::uint64_t expected_epoch,
    ReplicationManager& region_replication,
    ClientID client,
    const EntityRegistry& entities,
    const SpatialHashGrid& spatial,
    ReplicationOutbox& outbox,
    ReplicationPriority priority = ReplicationPriority::Normal) {
    RegionReplicationPublishResult result;
    gate.commit_if_authoritative(
        region, local_server, expected_epoch,
        [&](RegionID authorized_region, ServerID, std::uint64_t authorized_epoch) {
            result.authorized = true;
            result.batch = region_replication.build_region(
                client, authorized_region, entities, spatial);

            if (!region_replication.can_commit(client, result.batch)) {
                result.send.status = dwe::network::SendStatus::Failed;
                return false;
            }

            auto chunks = BinaryReplicationCodec::encode(
                result.batch,
                dwe::core::kMaxChannelDataSize -
                    kRegionReplicationEnvelopeHeaderSize);
            result.send.total_chunks = chunks.size();

            std::vector<std::vector<std::uint8_t>> envelopes;
            envelopes.reserve(chunks.size());
            for (const auto& chunk : chunks) {
                std::vector<std::uint8_t> envelope;
                if (!RegionReplicationEnvelopeCodec::encode(
                        authorized_region, authorized_epoch, chunk, envelope)) {
                    result.send.status = dwe::network::SendStatus::Failed;
                    return false;
                }
                envelopes.push_back(std::move(envelope));
            }

            if (!outbox.enqueue_batch(client, priority, std::move(envelopes))) {
                result.send.status = dwe::network::SendStatus::QueueFull;
                return false;
            }

            result.send.accepted_chunks = result.send.total_chunks;
            result.send.committed = region_replication.commit(client, result.batch);
            if (!result.send.committed)
                result.send.status = dwe::network::SendStatus::Failed;
            return result.send.complete();
        });
    return result;
}

} // namespace dwe::world
