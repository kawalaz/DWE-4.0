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

            std::vector<std::vector<std::uint8_t>> chunks;
            try {
                chunks = BinaryReplicationCodec::encode(
                    result.batch,
                    dwe::core::kMaxChannelDataSize -
                        kRegionReplicationEnvelopeHeaderSize);
            } catch (...) {
                region_replication.discard_uncommitted(client, result.batch);
                throw;
            }
            result.send.total_chunks = chunks.size();

            std::vector<std::vector<std::uint8_t>> envelopes;
            envelopes.reserve(chunks.size());
            for (const auto& chunk : chunks) {
                std::vector<std::uint8_t> envelope;
                if (!RegionReplicationEnvelopeCodec::encode(
                        authorized_region, authorized_epoch, chunk, envelope)) {
                    region_replication.discard_uncommitted(client, result.batch);
                    result.send.status = dwe::network::SendStatus::Failed;
                    return false;
                }
                envelopes.push_back(std::move(envelope));
            }

            if (!outbox.enqueue_batch(client, priority, std::move(envelopes))) {
                region_replication.discard_uncommitted(client, result.batch);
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


template <class SendFn>
inline dwe::network::SendStatus publish_region_authority_update(
    const RegionRoutingAdmissionGate& gate, RegionID region, ServerID local_server,
    std::uint64_t committed_epoch, SendFn&& send) {
    auto status = dwe::network::SendStatus::Failed;
    gate.commit_if_authoritative(region, local_server, committed_epoch,
        [&](RegionID authorized_region, ServerID, std::uint64_t epoch) {
            std::vector<std::uint8_t> wire;
            if (!RegionAuthorityUpdateCodec::encode(
                    RegionAuthorityUpdate{authorized_region, epoch}, wire)) return false;
            status = send(std::span<const std::uint8_t>(wire.data(), wire.size()));
            return status == dwe::network::SendStatus::Ok;
        });
    return status;
}

// Queue the authority fence in the same per-client outbox and priority lane as
// the first snapshot from the new owner. FIFO within that lane preserves DWLU-before-snapshot
// even when transport dispatch is deferred. The caller must use the same priority for the
// immediately following region snapshot and serialize both enqueues on the host world thread.
inline dwe::network::SendStatus queue_region_authority_update(
    const RegionRoutingAdmissionGate& gate, RegionID region, ServerID local_server,
    std::uint64_t committed_epoch, ReplicationOutbox& outbox, ClientID client,
    ReplicationPriority priority = ReplicationPriority::Normal) {
    auto status = dwe::network::SendStatus::Failed;
    gate.commit_if_authoritative(region, local_server, committed_epoch,
        [&](RegionID authorized_region, ServerID, std::uint64_t epoch) {
            std::vector<std::uint8_t> wire;
            if (!RegionAuthorityUpdateCodec::encode(
                    RegionAuthorityUpdate{authorized_region, epoch}, wire)) return false;
            std::vector<std::vector<std::uint8_t>> batch;
            batch.push_back(std::move(wire));
            if (!outbox.enqueue_batch(client, priority, std::move(batch))) {
                status = dwe::network::SendStatus::QueueFull;
                return false;
            }
            status = dwe::network::SendStatus::Ok;
            return true;
        });
    return status;
}

// Success means admission to the session's reliable-ordered WorldSync queue,
// not delivery. Call after durable lease transfer and serialize before new-owner
// replication publication for the same client session.
inline dwe::network::SendStatus send_region_authority_update(
    const RegionRoutingAdmissionGate& gate, RegionID region, ServerID local_server,
    std::uint64_t committed_epoch, dwe::network::Server& server,
    dwe::core::SessionId session) {
    return publish_region_authority_update(gate, region, local_server, committed_epoch,
        [&](std::span<const std::uint8_t> wire) {
            return server.send(session, dwe::core::ChannelId::WorldSync, wire);
        });
}

} // namespace dwe::world
