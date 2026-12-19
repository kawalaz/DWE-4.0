#pragma once

#include "dwe/core/Packet.h"
#include "dwe/world/ReplicationWire.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>

namespace dwe::world {

// A receiver belongs to exactly one authenticated client session. The caller drains
// ClientConnection::drain_delivered() and forwards WorldSync messages here.
enum class ReplicationReceiveStatus : std::uint8_t {
    IgnoredWrongSession,
    IgnoredWrongChannel,
    PendingOrRejected,
    Applied,
    ApplyFailed,
};

class ReplicationClientReceiver {
public:
    using ApplyFn = std::function<bool(const ReplicationBatch&)>;

    explicit ReplicationClientReceiver(
        dwe::core::SessionId session_id,
        std::size_t max_pending_batches = 8,
        std::size_t max_buffered_bytes = 2u << 20,
        std::chrono::milliseconds assembly_timeout = std::chrono::milliseconds(1000))
        : session_id_(session_id),
          assembler_(max_pending_batches, max_buffered_bytes, assembly_timeout) {
        if (session_id_ == 0) throw std::invalid_argument("replication receiver requires a valid session");
    }

    // ApplyFn must apply a complete batch atomically. Returning false leaves the
    // receiver sequence unchanged, allowing the caller to request/replay the batch.
    ReplicationReceiveStatus accept(
        const dwe::core::ChannelMessage& message,
        const ApplyFn& apply,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        if (message.session_id != session_id_) {
            return ReplicationReceiveStatus::IgnoredWrongSession;
        }
        if (message.channel != dwe::core::ChannelId::WorldSync) {
            return ReplicationReceiveStatus::IgnoredWrongChannel;
        }

        ReplicationBatch decoded;
        if (!BinaryReplicationCodec::decode(message.data, decoded) ||
            decoded.sequence == 0 || decoded.sequence <= last_applied_sequence_) {
            return ReplicationReceiveStatus::PendingOrRejected;
        }
        if (!initialized_ && decoded.kind != ReplicationKind::Snapshot) {
            return ReplicationReceiveStatus::PendingOrRejected;
        }
        if (initialized_ && decoded.kind == ReplicationKind::Delta &&
            (last_applied_sequence_ == std::numeric_limits<std::uint64_t>::max() ||
             decoded.sequence != last_applied_sequence_ + 1)) {
            return ReplicationReceiveStatus::PendingOrRejected;
        }

        auto complete = assembler_.accept(message.data, now);
        if (!complete) return ReplicationReceiveStatus::PendingOrRejected;
        if (complete->sequence <= last_applied_sequence_ ||
            (!initialized_ && complete->kind != ReplicationKind::Snapshot) ||
            (initialized_ && complete->kind == ReplicationKind::Delta &&
             (last_applied_sequence_ == UINT64_MAX ||
              complete->sequence != last_applied_sequence_ + 1))) {
            return ReplicationReceiveStatus::PendingOrRejected;
        }
        if (!apply || !apply(*complete)) {
            return ReplicationReceiveStatus::ApplyFailed;
        }

        last_applied_sequence_ = complete->sequence;
        initialized_ = true;
        return ReplicationReceiveStatus::Applied;
    }

    void expire(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        assembler_.expire(now);
    }

    std::uint64_t last_applied_sequence() const noexcept { return last_applied_sequence_; }
    bool initialized() const noexcept { return initialized_; }
    std::size_t pending_batches() const noexcept { return assembler_.pending_batches(); }
    std::size_t pending_bytes() const noexcept { return assembler_.pending_bytes(); }

private:
    dwe::core::SessionId session_id_{0};
    ReplicationChunkAssembler assembler_;
    std::uint64_t last_applied_sequence_{0};
    bool initialized_{false};
};

} // namespace dwe::world
