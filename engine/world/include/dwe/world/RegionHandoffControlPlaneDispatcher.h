#pragma once

#include "dwe/world/ControlPlaneService.h"
#include "dwe/world/RegionHandoffControlPlaneAdapter.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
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
    // Bounds sequence tracking for control messages whose transfer state is owned by the host.
    std::size_t max_control_sequence_entries{4096};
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

enum class RegionHandoffInterruptionReason : std::uint8_t { PeerUnavailable, TimedOut };

// Consumes immutable ControlPlaneService events on one serialized host/control-plane
// consumer thread. The callback must enqueue immutable work for the world/simulation
// thread; it must not mutate live world state on the TLS I/O worker or this consumer.
class RegionHandoffControlPlaneDispatcher {
public:
    using QueueFn = RegionHandoffControlPlaneAdapter::QueueFn;
    using MessageFn = std::function<bool(dwe::core::SessionId, ServerID,
                                         const RegionHandoffWireMessage&)>;
    using ControlMessageFn = MessageFn;
    using TransferInterruptedFn = std::function<void(dwe::core::SessionId, ServerID, std::uint64_t, RegionID, std::uint64_t, RegionHandoffInterruptionReason)>;

    RegionHandoffControlPlaneDispatcher(
        ServerID local_server, const IAuthenticatedServerTransport& identity_source,
        QueueFn queue, MessageFn dispatch,
        RegionHandoffDispatcherLimits limits = {}, ControlMessageFn control = {},
        TransferInterruptedFn interrupted = {})
        : adapter_(local_server, identity_source, std::move(queue), limits.max_peers),
          dispatch_(std::move(dispatch)), control_(std::move(control)),
          interrupted_(std::move(interrupted)), limits_(limits) {
        if (!local_server || limits_.max_peers == 0 ||
            limits_.max_active_transfers == 0 || limits_.max_transfers_per_peer == 0 ||
            limits_.max_reserved_bytes == 0 || limits_.max_reserved_bytes_per_peer == 0 ||
            limits_.max_control_sequence_entries == 0 ||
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
            const auto key = it->first;
            notify_interrupted(key, it->second, RegionHandoffInterruptionReason::TimedOut);
            release(key.first, it->second);
            it = transfers_.erase(it);
            inbound_sequences_.erase(key);
            outbound_sequences_.erase(key);
            ++removed;
        }
        for (auto it = completed_transfers_.begin(); it != completed_transfers_.end();) {
            if (now < it->second) { ++it; continue; }
            const auto key = it->first;
            it = completed_transfers_.erase(it);
            inbound_sequences_.erase(key);
            outbound_sequences_.erase(key);
            sequence_deadlines_.erase(key);
        }
        for (auto it = sequence_deadlines_.begin(); it != sequence_deadlines_.end();) {
            const auto key = it->first;
            if (now < it->second || transfers_.contains(key) ||
                completed_transfers_.contains(key)) {
                ++it;
                continue;
            }
            inbound_sequences_.erase(key);
            outbound_sequences_.erase(key);
            it = sequence_deadlines_.erase(it);
        }
        return removed;
    }

    // The host calls this only after RegionHandoffCoordinator confirms that the
    // transfer is committed/activated. Quota is released immediately, while a
    // bounded tombstone rejects delayed or replayed frames until the transfer
    // timeout elapses. Control-message sequence state is retained for that period.
    bool complete_transfer(
        dwe::core::SessionId session, std::uint64_t transfer_id,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        const TransferKey key{session, transfer_id};
        const auto it = transfers_.find(key);
        if (it != transfers_.end() && now >= it->second.deadline) {
            notify_interrupted(key, it->second, RegionHandoffInterruptionReason::TimedOut);
            release(session, it->second);
            transfers_.erase(it);
            inbound_sequences_.erase(key);
            outbound_sequences_.erase(key);
            sequence_deadlines_.erase(key);
            return false;
        }
        if (it == transfers_.end() ||
            completed_transfers_.size() >= limits_.max_control_sequence_entries ||
            it->second.received_chunk_bytes != it->second.declared_payload_bytes ||
            std::find(it->second.received_chunks.begin(), it->second.received_chunks.end(), false) !=
                it->second.received_chunks.end())
            return false;
        release(session, it->second);
        transfers_.erase(it);
        completed_transfers_.emplace(key, now + limits_.transfer_timeout);
        sequence_deadlines_.erase(key);
        return true;
    }

    // Send protocol control messages through the same authenticated, bounded mTLS queue.
    // A true result means only that ControlPlaneService admitted the frame.
    bool send_ack(dwe::core::SessionId session, std::uint64_t transfer_id,
                  RegionID region, std::uint64_t source_epoch,
                  std::uint64_t acknowledged_sequence, std::uint8_t status = 0) {
        if (status > 7 || acknowledged_sequence == 0) return false;
        RegionHandoffWireMessage message;
        message.kind = RegionHandoffMessageKind::Ack;
        message.transfer_id = transfer_id;
        message.region = region;
        message.source_epoch = source_epoch;
        message.payload = sequence_reason_payload(acknowledged_sequence, status);
        return send_control(session, std::move(message));
    }

    bool send_nack(dwe::core::SessionId session, std::uint64_t transfer_id,
                   RegionID region, std::uint64_t source_epoch,
                   std::uint64_t rejected_sequence, std::uint8_t reason) {
        if (reason > 7 || rejected_sequence == 0) return false;
        RegionHandoffWireMessage message;
        message.kind = RegionHandoffMessageKind::Nack;
        message.transfer_id = transfer_id;
        message.region = region;
        message.source_epoch = source_epoch;
        message.payload = sequence_reason_payload(rejected_sequence, reason);
        return send_control(session, std::move(message));
    }

    bool send_status(dwe::core::SessionId session, std::uint64_t transfer_id,
                     RegionID region, std::uint64_t source_epoch,
                     std::uint8_t phase, std::uint64_t last_sequence) {
        if (phase > 10 || last_sequence == 0) return false;
        RegionHandoffWireMessage message;
        message.kind = RegionHandoffMessageKind::Status;
        message.transfer_id = transfer_id;
        message.region = region;
        message.source_epoch = source_epoch;
        message.payload.push_back(phase);
        append_u64(message.payload, last_sequence);
        return send_control(session, std::move(message));
    }

    bool send_abort(dwe::core::SessionId session, std::uint64_t transfer_id,
                    RegionID region, std::uint64_t source_epoch, std::uint8_t reason) {
        if (reason > 7) return false;
        RegionHandoffWireMessage message;
        message.kind = RegionHandoffMessageKind::Abort;
        message.transfer_id = transfer_id;
        message.region = region;
        message.source_epoch = source_epoch;
        message.payload.push_back(reason);
        return send_control(session, std::move(message));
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
        std::size_t declared_payload_bytes{0};
        std::size_t received_chunk_bytes{0};
        std::vector<bool> received_chunks;
        std::chrono::steady_clock::time_point deadline{};
    };

    using TransferKey = std::pair<dwe::core::SessionId, std::uint64_t>;

    void notify_interrupted(const TransferKey& key, const Transfer& transfer,
                             RegionHandoffInterruptionReason reason) {
        if (!interrupted_) return;
        const auto peer = adapter_.peer_for(key.first);
        if (peer)
            interrupted_(key.first, *peer, key.second, transfer.region,
                         transfer.source_epoch, reason);
    }

    RegionHandoffDispatchResult unbind(dwe::core::SessionId session) {
        const auto peer = adapter_.peer_for(session);
        for (auto it = transfers_.begin(); it != transfers_.end();) {
            if (it->first.first != session) { ++it; continue; }
            if (peer && interrupted_)
                interrupted_(session, *peer, it->first.second, it->second.region,
                             it->second.source_epoch,
                             RegionHandoffInterruptionReason::PeerUnavailable);
            release(session, it->second);
            it = transfers_.erase(it);
        }
        const bool was_bound = adapter_.unbind_session(session);
        peer_reserved_bytes_.erase(session);
        for (auto it = inbound_sequences_.begin(); it != inbound_sequences_.end();)
            it = it->first.first == session ? inbound_sequences_.erase(it) : std::next(it);
        for (auto it = outbound_sequences_.begin(); it != outbound_sequences_.end();)
            it = it->first.first == session ? outbound_sequences_.erase(it) : std::next(it);
        for (auto it = completed_transfers_.begin(); it != completed_transfers_.end();)
            it = it->first.first == session ? completed_transfers_.erase(it) : std::next(it);
        for (auto it = sequence_deadlines_.begin(); it != sequence_deadlines_.end();)
            it = it->first.first == session ? sequence_deadlines_.erase(it) : std::next(it);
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

    static void append_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
        for (int shift = 56; shift >= 0; shift -= 8)
            out.push_back(static_cast<std::uint8_t>(value >> shift));
    }

    static std::vector<std::uint8_t> sequence_reason_payload(
        std::uint64_t sequence, std::uint8_t reason) {
        std::vector<std::uint8_t> payload;
        payload.reserve(9);
        append_u64(payload, sequence);
        payload.push_back(reason);
        return payload;
    }

    bool send_control(dwe::core::SessionId session, RegionHandoffWireMessage message) {
        const auto peer = adapter_.peer_for(session);
        if (!peer || !message.transfer_id || !message.region || !message.source_epoch)
            return false;
        const TransferKey key{session, message.transfer_id};
        if (!outbound_sequences_.contains(key) &&
            outbound_sequences_.size() >= limits_.max_control_sequence_entries)
            return false;
        auto& next = outbound_sequences_[key];
        if (next == std::numeric_limits<std::uint64_t>::max()) return false;
        message.sender = adapter_.local_server();
        message.target = *peer;
        message.message_sequence = ++next;
        if (adapter_.send(session, message)) {
            sequence_deadlines_[key] = std::chrono::steady_clock::now() + limits_.transfer_timeout;
            return true;
        }
        --next;
        if (next == 0) outbound_sequences_.erase(key);
        return false;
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
        if (completed_transfers_.contains(key))
            return RegionHandoffDispatchResult::Rejected;
        auto it = transfers_.find(key);

        if (it != transfers_.end() && now >= it->second.deadline) {
            notify_interrupted(key, it->second, RegionHandoffInterruptionReason::TimedOut);
            release(session, it->second);
            transfers_.erase(it);
            inbound_sequences_.erase(key);
            outbound_sequences_.erase(key);
            sequence_deadlines_.erase(key);
            return RegionHandoffDispatchResult::Rejected;
        }

        if (message.kind == RegionHandoffMessageKind::Ack ||
            message.kind == RegionHandoffMessageKind::Nack ||
            message.kind == RegionHandoffMessageKind::Status ||
            message.kind == RegionHandoffMessageKind::Abort) {
            if (!control_) return RegionHandoffDispatchResult::Rejected;
            // An active transfer binds control messages to the same authenticated
            // peer, region, epoch and monotonically increasing message sequence.
            if (it != transfers_.end() &&
                (it->second.region != message.region ||
                 it->second.source_epoch != message.source_epoch))
                return RegionHandoffDispatchResult::Rejected;
            const auto previous = inbound_sequences_.find(key);
            if (previous == inbound_sequences_.end() &&
                inbound_sequences_.size() >= limits_.max_control_sequence_entries)
                return RegionHandoffDispatchResult::Rejected;
            if (previous != inbound_sequences_.end() &&
                message.message_sequence <= previous->second)
                return RegionHandoffDispatchResult::Rejected;
            // Let the host enqueue/process ABORT on its serialized world thread
            // before releasing transfer quota or discarding dispatcher state.
            if (!control_(session, *peer, message))
                return RegionHandoffDispatchResult::Rejected;
            inbound_sequences_[key] = message.message_sequence;
            if (message.kind == RegionHandoffMessageKind::Abort) {
                const bool had_active_transfer = it != transfers_.end();
                if (had_active_transfer) {
                    release(session, it->second);
                    transfers_.erase(it);
                }
                outbound_sequences_.erase(key);
                // Retain the accepted inbound sequence as a short-lived tombstone:
                // otherwise a replayed ABORT would look like a fresh control-only message.
                sequence_deadlines_[key] = now + limits_.transfer_timeout;
            } else if (it == transfers_.end()) {
                sequence_deadlines_[key] = now + limits_.transfer_timeout;
            } else {
                it->second.deadline = now + limits_.transfer_timeout;
            }
            return RegionHandoffDispatchResult::MessageDispatched;
        }

        if (message.kind == RegionHandoffMessageKind::Manifest) {
            if (it != transfers_.end() || transfers_.size() >= limits_.max_active_transfers)
                return RegionHandoffDispatchResult::Rejected;
            const auto previous = inbound_sequences_.find(key);
            if ((previous == inbound_sequences_.end() &&
                 inbound_sequences_.size() >= limits_.max_control_sequence_entries) ||
                (previous != inbound_sequences_.end() &&
                 message.message_sequence <= previous->second))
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
            transfer.declared_payload_bytes = payload_bytes;
            transfer.received_chunks.assign(chunk_count, false);
            transfer.deadline = now + limits_.transfer_timeout;
            transfers_.emplace(key, std::move(transfer));
            inbound_sequences_[key] = message.message_sequence;
            sequence_deadlines_.erase(key);
            reserved_bytes_ += payload_bytes;
            peer_reserved_bytes_[session] += payload_bytes;
            return RegionHandoffDispatchResult::MessageDispatched;
        }

        const auto previous = inbound_sequences_.find(key);
        if (it == transfers_.end() || it->second.region != message.region ||
            it->second.source_epoch != message.source_epoch ||
            previous == inbound_sequences_.end() ||
            message.message_sequence <= previous->second)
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
            if ((message.kind == RegionHandoffMessageKind::FinalDelta ||
                 message.kind == RegionHandoffMessageKind::FinalDeltaChunk) &&
                (transfer.received_chunk_bytes != transfer.declared_payload_bytes ||
                 std::find(transfer.received_chunks.begin(), transfer.received_chunks.end(), false) !=
                     transfer.received_chunks.end()))
                return RegionHandoffDispatchResult::Rejected;
            if (!dispatch_(session, *peer, message)) return RegionHandoffDispatchResult::Rejected;
        }
        inbound_sequences_[key] = message.message_sequence;
        sequence_deadlines_.erase(key);
        transfer.deadline = now + limits_.transfer_timeout;
        if (message.kind == RegionHandoffMessageKind::Abort) {
            release(session, transfer);
            transfers_.erase(it);
            inbound_sequences_.erase(key);
            outbound_sequences_.erase(key);
            sequence_deadlines_.erase(key);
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
    ControlMessageFn control_;
    TransferInterruptedFn interrupted_;
    RegionHandoffDispatcherLimits limits_;
    std::map<TransferKey, Transfer> transfers_;
    std::map<TransferKey, std::uint64_t> inbound_sequences_;
    std::map<TransferKey, std::uint64_t> outbound_sequences_;
    std::map<TransferKey, std::chrono::steady_clock::time_point> completed_transfers_;
    // Idle control-only sequence cursors expire; active transfers and tombstones own their lifetime.
    std::map<TransferKey, std::chrono::steady_clock::time_point> sequence_deadlines_;
    std::size_t reserved_bytes_{0};
    std::map<dwe::core::SessionId, std::size_t> peer_reserved_bytes_;
};

} // namespace dwe::world
