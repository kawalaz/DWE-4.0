#pragma once

#include "dwe/network/Server.h"
#include "dwe/world/ReplicationWire.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace dwe::world {

// Result of queueing a complete logical batch into DWEP's reliable WorldSync channel.
// A partial result is safe to retry: chunks already accepted by DWEP may be resent, and
// ReplicationChunkAssembler treats byte-identical duplicates as idempotent.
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
    auto chunks = BinaryReplicationCodec::encode(batch);
    ReplicationSendResult result;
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

} // namespace dwe::world
