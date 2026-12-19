#pragma once

#include "dwe/world/ControlPlaneService.h"
#include "dwe/world/RegionHandoffControlPlaneAdapter.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>

namespace dwe::world {

struct RegionHandoffDispatcherLimits {
    std::size_t max_peers{256};
    std::size_t max_active_transfers{1024};
    std::size_t max_transfers_per_peer{16};
    // Reserves the declared snapshot payload before accepting a manifest.
    std::size_t max_reserved_bytes{64u * 1024u * 1024u};
    std::size_t max_reserved_bytes_per_peer{8u * 1024u * 1024u};
    std::chrono::milliseconds transfer_timeout{10000};
};

enum class RegionHandoffDispatchResult : std::uint8_t {
    Ignored,
    PeerBound,
    PeerUnbound,
    MessageDispatched,
    Rejected,
    Expired
};

// Consumes immutable ControlPlaneService events on one serialized host/control-plane
// consumer thread. The callback must enqueue immutable work for the world/simulation
// thread; it must not mutate live world state on the TLS I/O worker or this consumer.
class RegionHandoffControlPlaneDispatcher {
public:
    using QueueFn = RegionHandoffControlPlaneAdapter::QueueFn;
    using MessageFn = std::function<bool(dwe::core::SessionId, ServerID,
                                         const RegionHandoffWireMessage&)>;

    RegionHandoffControlPlaneDispatcher(
        ServerID local_server, const IAuthenticatedServerTransport& identity_source,
        QueueFn queue, MessageFn dispatch,
        RegionHandoffDispatcherLimits limits = {})
        : adapter_(local_server, identity_source, std::move(queue), limits.max_peers),
          dispatch_(std::move(dispatch)), limits_(limits) {
        if (!local_server || limits_.max_peers == 0 ||
            limits_.max_active_transfers == 0 || limits_.max_transfers_per_peer == 0 ||
            limits_.max_reserved_bytes == 0 || limits_.max_reserved_bytes_per_peer == 0 ||
            limits_.transfer_timeout.count() <= 0 || !dispatch_)
            throw std::invalid_argument("invalid region handoff dispatcher configuration");
    }

    RegionHandoffDispatchResult consume(
        const ControlPlaneServiceEvent& event,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        switch (event.kind) {
        case ControlPlaneServiceEventKind::PeerAuthenticated:
            return adapter_.bind_session(event.session)
                ? RegionHandoffDispatchResult::PeerBound
                : RegionHandoffDispatchResult::Rejected;
        case ControlPlaneServiceEventKind::PeerDisconnected:
        case ControlPlaneServiceEventKind::PeerConnectFailed:
        case ControlPlaneServiceEventKind::PeerRemoved:
        case ControlPlaneServiceEventKind::PeerRetired:
            return unbind(event.session);
        case ControlPlaneServiceEventKind::FrameReceived:
            return receive(event.session, event.frame, now);
        default:
            return RegionHandoffDispatchResult::Ignored;
        }
    }

    // Expiration is explicit so the host can call it from its normal event-drain loop.
    // It releases reserved quota; it does not send a remote abort or imply recovery.
    std::size_t expire(
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        std::size_t removed = 0;
        for (auto it = transfers_.begin(); it != transfers_.end();) {
            if (now < it->second.deadline) { ++it; continue; }
            release(it->first.first, it->second);
            it = transfers_.erase(it);
            ++removed;
        }
        return removed;
    }

    std::size_t active_transfers() const noexcept { return transfers_.size(); }
    std::size_t reserved_bytes() const noexcept { return reserved_bytes_; }
    std::size_t reserved_bytes_for(dwe::core::SessionId session) const noexcept {
        const auto it = peer_reserved_bytes_.find(session);
        return it == peer_reserved_bytes_.end() ? 0 : it->second;
    }
    std::size_t bound_peers() const noexcept { return adapter_.peer_count(); }

private:
    struct Transfer {
        RegionID region{};
        std::uint64_t source_epoch{0};
        std::uint64_t last_message_sequence{0};
        std::size_t declared_payload_bytes{0};
        std::size_t received_chunk_bytes{0};
        std::vector<bool> received_chunks;
        std::chrono::steady_clock::time_point deadline{};
    };

    using TransferKey = std::pair<dwe::core::SessionId, std::uint64_t>;

    RegionHandoffDispatchResult unbind(dwe::core::SessionId session) {
        const bool was_bound = adapter_.unbind_session(session);
        for (auto it = transfers_.begin(); it != transfers_.end();) {
            if (it->first.first != session) { ++it; continue; }
            release(session, it->second);
            it = transfers_.erase(it);
        }
        peer_reserved_bytes_.erase(session);
        return was_bound ? RegionHandoffDispatchResult::PeerUnbound
                         : RegionHandoffDispatchResult::Ignored;
    }

    void release(dwe::core::SessionId session, const Transfer& transfer) noexcept {
        reserved_bytes_ -= std::min(reserved_bytes_, transfer.declared_payload_bytes);
        auto it = peer_reserved_bytes_.find(session);
        if (it != peer_reserved_bytes_.end()) {
            it->second -= std::min(it->second, transfer.declared_payload_bytes);
            if (it->second == 0) peer_reserved_bytes_.erase(it);
        }
    }

    RegionHandoffDispatchResult receive(
        dwe::core::SessionId session, const ServerControlFrame& frame,
        std::chrono::steady_clock::time_point now) {
        if (frame.kind != ServerControlFrameKind::Handoff)
            return RegionHandoffDispatchResult::Ignored;

        RegionHandoffWireMessage message;
        if (!adapter_.receive(session, frame, message)) return RegionHandoffDispatchResult::Rejected;
        const auto peer = adapter_.peer_for(session);
        if (!peer) return RegionHandoffDispatchResult::Rejected;

        const TransferKey key{session, message.transfer_id};
        auto it = transfers_.find(key);
        if (message.kind == RegionHandoffMessageKind::Manifest) {
            if (it != transfers_.end() || transfers_.size() >= limits_.max_active_transfers)
                return RegionHandoffDispatchResult::Rejected;
            std::size_t pos = 16; // snapshot sequence + checksum
            auto read_u32 = [&]() -> std::uint32_t {
                const auto& p = message.payload;
                const auto value = (std::uint32_t(p[pos]) << 24) |
                    (std::uint32_t(p[pos + 1]) << 16) |
                    (std::uint32_t(p[pos + 2]) << 8) | std::uint32_t(p[pos + 3]);
                pos += 4;
                return value;
            };
            (void)read_u32(); // entity count is bounded by the wire codec
            const auto payload_bytes = static_cast<std::size_t>(read_u32());
            const auto chunk_count = static_cast<std::size_t>(read_u32());
            if (payload_bytes == 0 || chunk_count == 0 ||
                payload_bytes > limits_.max_reserved_bytes ||
                chunk_count > payload_bytes ||
                active_for_peer(session) >= limits_.max_transfers_per_peer ||
                payload_bytes > limits_.max_reserved_bytes - reserved_bytes_ ||
                payload_bytes > limits_.max_reserved_bytes_per_peer -
                    std::min(limits_.max_reserved_bytes_per_peer, reserved_bytes_for(session)))
                return RegionHandoffDispatchResult::Rejected;

            if (!dispatch_(session, *peer, message)) return RegionHandoffDispatchResult::Rejected;
            Transfer transfer;
            transfer.region = message.region;
            transfer.source_epoch = message.source_epoch;
            transfer.last_message_sequence = message.message_sequence;
            transfer.declared_payload_bytes = payload_bytes;
            transfer.received_chunks.assign(chunk_count, false);
            transfer.deadline = now + limits_.transfer_timeout;
            transfers_.emplace(key, std::move(transfer));
            reserved_bytes_ += payload_bytes;
            peer_reserved_bytes_[session] += payload_bytes;
            return RegionHandoffDispatchResult::MessageDispatched;
        }

        if (it == transfers_.end() || it->second.region != message.region ||
            it->second.source_epoch != message.source_epoch ||
            message.message_sequence <= it->second.last_message_sequence)
            return RegionHandoffDispatchResult::Rejected;

        auto& transfer = it->second;
        if (message.kind == RegionHandoffMessageKind::SnapshotChunk) {
            const auto& payload = message.payload;
            const auto index = (std::uint32_t(payload[0]) << 24) |
                (std::uint32_t(payload[1]) << 16) |
                (std::uint32_t(payload[2]) << 8) | std::uint32_t(payload[3]);
            const auto chunk_bytes = payload.size() - 4;
            if (index >= transfer.received_chunks.size() ||
                transfer.received_chunks[index] ||
                chunk_bytes > transfer.declared_payload_bytes -
                    std::min(transfer.declared_payload_bytes, transfer.received_chunk_bytes))
                return RegionHandoffDispatchResult::Rejected;
            if (!dispatch_(session, *peer, message)) return RegionHandoffDispatchResult::Rejected;
            transfer.received_chunks[index] = true;
            transfer.received_chunk_bytes += chunk_bytes;
        } else {
            if (message.kind == RegionHandoffMessageKind::FinalDelta &&
                (transfer.received_chunk_bytes != transfer.declared_payload_bytes ||
                 std::find(transfer.received_chunks.begin(), transfer.received_chunks.end(), false) !=
                     transfer.received_chunks.end()))
                return RegionHandoffDispatchResult::Rejected;
            if (!dispatch_(session, *peer, message)) return RegionHandoffDispatchResult::Rejected;
        }
        transfer.last_message_sequence = message.message_sequence;
        transfer.deadline = now + limits_.transfer_timeout;
        if (message.kind == RegionHandoffMessageKind::Abort) {
            release(session, transfer);
            transfers_.erase(it);
        }
        return RegionHandoffDispatchResult::MessageDispatched;
    }

    std::size_t active_for_peer(dwe::core::SessionId session) const noexcept {
        std::size_t count = 0;
        for (const auto& entry : transfers_)
            if (entry.first.first == session) ++count;
        return count;
    }

    RegionHandoffControlPlaneAdapter adapter_;
    MessageFn dispatch_;
    RegionHandoffDispatcherLimits limits_;
    std::map<TransferKey, Transfer> transfers_;
    std::size_t reserved_bytes_{0};
    std::map<dwe::core::SessionId, std::size_t> peer_reserved_bytes_;
};

} // namespace dwe::world
