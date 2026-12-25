#pragma once

#include "dwe/network/Server.h"
#include "dwe/world/ReplicationWire.h"

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <utility>
#include <span>

namespace dwe::world {

// Result of admitting a complete logical batch to the bounded per-client outbox or directly
// to DWEP. A queued batch is retained until transport acceptance; retries may resend identical chunks.
struct ReplicationSendResult {
    dwe::network::SendStatus status{dwe::network::SendStatus::Ok};
    std::size_t accepted_chunks{0};
    std::size_t total_chunks{0};
    bool committed{false};

    bool complete() const noexcept {
        return status == dwe::network::SendStatus::Ok &&
               accepted_chunks == total_chunks && committed;
    }
};

// All DWRP chunks use ReliableOrdered WorldSync. Snapshot is UnreliableSequenced, so sending
// chunks separately over Snapshot would cause earlier chunks to be discarded as newer chunks
// arrive. Using WorldSync also gives ReplicationManager a safe enqueue commit point.
inline ReplicationSendResult send_replication_batch(
    dwe::network::Server& server,
    ReplicationManager& replication,
    ClientID client,
    dwe::core::SessionId session,
    const ReplicationBatch& batch) {
    ReplicationSendResult result;
    if (!replication.can_commit(client, batch)) {
        result.status = dwe::network::SendStatus::Failed;
        return result;
    }
    auto chunks = BinaryReplicationCodec::encode(batch);
    result.total_chunks = chunks.size();

    for (const auto& chunk : chunks) {
        const auto status = server.send(
            session,
            dwe::core::ChannelId::WorldSync,
            std::span<const std::uint8_t>(chunk.data(), chunk.size()));
        if (status != dwe::network::SendStatus::Ok) {
            result.status = status;
            return result;
        }
        ++result.accepted_chunks;
    }

    result.committed = replication.commit(client, batch);
    return result;
}


 // Atomically queues every encoded chunk. ReplicationManager commits only after the outbox
 // has accepted the whole batch; a later transport rejection leaves the packet at the queue head.
inline ReplicationSendResult queue_replication_batch(
    ReplicationOutbox& outbox,
    ReplicationManager& replication,
    ClientID client,
    const ReplicationBatch& batch,
    ReplicationPriority priority = ReplicationPriority::Normal) {
    ReplicationSendResult result;
    if (!replication.can_commit(client, batch)) {
        result.status = dwe::network::SendStatus::Failed;
        return result;
    }
    std::vector<std::vector<std::uint8_t>> chunks;
    try {
        chunks = BinaryReplicationCodec::encode(batch);
    } catch (...) {
        replication.discard_uncommitted(client, batch);
        throw;
    }
    result.total_chunks = chunks.size();
    if (!outbox.enqueue_batch(client, priority, std::move(chunks))) {
        replication.discard_uncommitted(client, batch);
        result.status = dwe::network::SendStatus::QueueFull;
        return result;
    }
    result.accepted_chunks = result.total_chunks;
    result.committed = replication.commit(client, batch);
    return result;
}

// Flushes queued packets through the authenticated reliable-ordered WorldSync channel.
// Failed sends stay queued and do not consume the client's byte tokens.
inline std::size_t flush_replication_outbox(
    dwe::network::Server& server,
    ReplicationOutbox& outbox,
    ClientID client,
    dwe::core::SessionId session,
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now(),
    std::size_t max_packets = 64) {
    return outbox.dispatch(client, [&](std::span<const std::uint8_t> packet) {
        return server.send(session, dwe::core::ChannelId::WorldSync, packet) ==
               dwe::network::SendStatus::Ok;
    }, now, max_packets);
}

} // namespace dwe::world
