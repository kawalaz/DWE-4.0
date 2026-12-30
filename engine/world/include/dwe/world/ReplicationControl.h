#pragma once

#include <cstddef>
#include <cstdint>
#include "dwe/core/Packet.h"
#include "dwe/world/WorldReplication.h"

#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace dwe::world {

inline constexpr std::uint32_t kReplicationControlMagic = 0x44575241; // "DWRA"
inline constexpr std::uint8_t kReplicationControlVersion = 1;
inline constexpr std::uint8_t kScopedReplicationControlVersion = 2;
inline constexpr std::size_t kReplicationControlWireSize = 14;
inline constexpr std::size_t kScopedReplicationControlWireSize = 30;

enum class ReplicationControlKind : std::uint8_t {
    Acknowledgement = 1,
    ResyncRequest = 2,
};

struct ReplicationControlMessage {
    ReplicationControlKind kind{ReplicationControlKind::Acknowledgement};
    std::uint64_t sequence{0};
    RegionID region{};
    std::uint64_t ownership_epoch{0};
};

class ReplicationControlCodec {
public:
    static std::vector<std::uint8_t> encode(const ReplicationControlMessage& message) {
        const bool scoped = static_cast<bool>(message.region) ||
                            message.ownership_epoch != 0;
        if (message.sequence == 0 ||
            (message.kind != ReplicationControlKind::Acknowledgement &&
             message.kind != ReplicationControlKind::ResyncRequest) ||
            (scoped && (!message.region || message.ownership_epoch == 0))) {
            throw std::invalid_argument("invalid replication control message");
        }

        std::vector<std::uint8_t> wire;
        wire.reserve(scoped ? kScopedReplicationControlWireSize
                            : kReplicationControlWireSize);
        write_u32(wire, kReplicationControlMagic);
        wire.push_back(scoped ? kScopedReplicationControlVersion
                              : kReplicationControlVersion);
        wire.push_back(static_cast<std::uint8_t>(message.kind));
        write_u64(wire, message.sequence);
        if (scoped) {
            write_u64(wire, message.region.value);
            write_u64(wire, message.ownership_epoch);
        }
        return wire;
    }

    static bool decode(const std::vector<std::uint8_t>& wire,
                       ReplicationControlMessage& message) noexcept {
        if (wire.size() != kReplicationControlWireSize &&
            wire.size() != kScopedReplicationControlWireSize) return false;
        std::size_t offset = 0;
        std::uint32_t magic = 0;
        if (!read_u32(wire, offset, magic) || magic != kReplicationControlMagic)
            return false;
        const auto version = wire[offset++];
        if ((version == kReplicationControlVersion &&
             wire.size() != kReplicationControlWireSize) ||
            (version == kScopedReplicationControlVersion &&
             wire.size() != kScopedReplicationControlWireSize) ||
            (version != kReplicationControlVersion &&
             version != kScopedReplicationControlVersion)) return false;

        const auto kind = wire[offset++];
        if (kind != static_cast<std::uint8_t>(ReplicationControlKind::Acknowledgement) &&
            kind != static_cast<std::uint8_t>(ReplicationControlKind::ResyncRequest)) return false;

        std::uint64_t sequence = 0;
        if (!read_u64(wire, offset, sequence) || sequence == 0) return false;
        RegionID region{};
        std::uint64_t ownership_epoch = 0;
        if (version == kScopedReplicationControlVersion &&
            (!read_u64(wire, offset, region.value) || !region ||
             !read_u64(wire, offset, ownership_epoch) || ownership_epoch == 0))
            return false;
        message = {static_cast<ReplicationControlKind>(kind), sequence,
                   region, ownership_epoch};
        return true;
    }

private:
    static void write_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
        for (int shift = 24; shift >= 0; shift -= 8)
            out.push_back(static_cast<std::uint8_t>(value >> shift));
    }
    static void write_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
        for (int shift = 56; shift >= 0; shift -= 8)
            out.push_back(static_cast<std::uint8_t>(value >> shift));
    }
    static bool read_u32(const std::vector<std::uint8_t>& in, std::size_t& offset,
                         std::uint32_t& value) noexcept {
        if (offset + 4 > in.size()) return false;
        value = 0;
        for (int i = 0; i < 4; ++i) value = (value << 8) | in[offset++];
        return true;
    }
    static bool read_u64(const std::vector<std::uint8_t>& in, std::size_t& offset,
                         std::uint64_t& value) noexcept {
        if (offset + 8 > in.size()) return false;
        value = 0;
        for (int i = 0; i < 8; ++i) value = (value << 8) | in[offset++];
        return true;
    }
};

// Tracks application delivery, which is distinct from DWEP transport acknowledgement.
// A client remains snapshot-required until it acknowledges the latest sent snapshot.
class ReplicationAckTracker {
    struct ClientState {
        std::uint64_t highest_sent{0};
        std::uint64_t last_acknowledged{0};
        std::uint64_t snapshot_sequence{0};
        bool snapshot_required{true};
        RegionID region{};
        std::uint64_t ownership_epoch{0};
    };
    std::unordered_map<std::uint64_t, ClientState> clients_;

public:
    bool add_client(ClientID client_id) {
        if (!client_id) return false;
        return clients_.emplace(client_id.value, ClientState{}).second;
    }

    bool remove_client(ClientID client_id) {
        return clients_.erase(client_id.value) != 0;
    }

    bool note_sent(ClientID client_id, std::uint64_t sequence, bool snapshot) {
        auto it = clients_.find(client_id.value);
        if (it == clients_.end() || sequence == 0 ||
            sequence <= it->second.highest_sent) return false;
        it->second.highest_sent = sequence;
        if (snapshot) {
            it->second.snapshot_sequence = sequence;
            it->second.snapshot_required = true;
        }
        return true;
    }

    bool can_set_scope(ClientID client_id, RegionID region,
                       std::uint64_t ownership_epoch) const noexcept {
        auto it = clients_.find(client_id.value);
        return it != clients_.end() && region && ownership_epoch != 0 &&
               (it->second.region != region ||
                ownership_epoch >= it->second.ownership_epoch);
    }

    bool set_scope(ClientID client_id, RegionID region, std::uint64_t ownership_epoch) {
        if (!can_set_scope(client_id, region, ownership_epoch)) return false;
        auto it = clients_.find(client_id.value);
        auto& state = it->second;
        if (state.region == region && state.ownership_epoch == ownership_epoch) return true;
        state.region = region;
        state.ownership_epoch = ownership_epoch;
        state.highest_sent = 0;
        state.last_acknowledged = 0;
        state.snapshot_sequence = 0;
        state.snapshot_required = true;
        return true;
    }

    bool scope_matches(ClientID client_id, RegionID region,
                       std::uint64_t ownership_epoch) const noexcept {
        auto it = clients_.find(client_id.value);
        return it != clients_.end() && it->second.region == region &&
               it->second.ownership_epoch == ownership_epoch;
    }

    bool acknowledge(ClientID client_id, const ReplicationControlMessage& message) {
        auto it = clients_.find(client_id.value);
        if (it == clients_.end() ||
            message.kind != ReplicationControlKind::Acknowledgement ||
            message.sequence == 0 ||
            message.region != it->second.region ||
            message.ownership_epoch != it->second.ownership_epoch ||
            message.sequence > it->second.highest_sent ||
            message.sequence < it->second.last_acknowledged) return false;
        auto& state = it->second;
        state.last_acknowledged = message.sequence;
        if (state.snapshot_sequence != 0 &&
            message.sequence >= state.snapshot_sequence)
            state.snapshot_required = false;
        return true;
    }

    bool acknowledge(ClientID client_id, std::uint64_t sequence) {
        return acknowledge(client_id,
            ReplicationControlMessage{ReplicationControlKind::Acknowledgement, sequence});
    }

    bool request_resync(ClientID client_id, const ReplicationControlMessage& message) {
        auto it = clients_.find(client_id.value);
        if (it == clients_.end() ||
            message.kind != ReplicationControlKind::ResyncRequest ||
            message.sequence == 0 ||
            message.region != it->second.region ||
            message.ownership_epoch != it->second.ownership_epoch ||
            message.sequence <= it->second.last_acknowledged) return false;
        const auto highest_recoverable = it->second.highest_sent ==
            std::numeric_limits<std::uint64_t>::max()
            ? it->second.highest_sent : it->second.highest_sent + 1;
        if (message.sequence > highest_recoverable) return false;
        it->second.snapshot_required = true;
        return true;
    }

    bool request_resync(ClientID client_id, std::uint64_t expected_sequence) {
        auto it = clients_.find(client_id.value);
        if (it == clients_.end()) return false;
        return request_resync(client_id,
            ReplicationControlMessage{ReplicationControlKind::ResyncRequest,
                                      expected_sequence, it->second.region,
                                      it->second.ownership_epoch});
    }

    bool snapshot_required(ClientID client_id) const noexcept {
        auto it = clients_.find(client_id.value);
        return it == clients_.end() || it->second.snapshot_required;
    }

    bool snapshot_in_flight(ClientID client_id) const noexcept {
        auto it = clients_.find(client_id.value);
        if (it == clients_.end()) return false;
        const auto& state = it->second;
        return state.snapshot_required && state.snapshot_sequence != 0 &&
               state.highest_sent >= state.snapshot_sequence &&
               state.last_acknowledged < state.snapshot_sequence;
    }

    std::uint64_t last_acknowledged(ClientID client_id) const noexcept {
        auto it = clients_.find(client_id.value);
        return it == clients_.end() ? 0 : it->second.last_acknowledged;
    }

    std::uint64_t highest_sent(ClientID client_id) const noexcept {
        auto it = clients_.find(client_id.value);
        return it == clients_.end() ? 0 : it->second.highest_sent;
    }

    bool has_unacknowledged(ClientID client_id) const noexcept {
        auto it = clients_.find(client_id.value);
        return it != clients_.end() &&
               it->second.highest_sent > it->second.last_acknowledged;
    }
};

enum class ReplicationControlStatus : std::uint8_t {
    IgnoredWrongChannel,
    Malformed,
    Acknowledged,
    ResyncRequested,
    Rejected,
};

// The caller must resolve the authenticated session to its ClientID before calling this.
// Session authentication is provided by DWEP; this adapter only validates the application
// control payload and updates per-client replication delivery state.
inline ReplicationControlStatus process_replication_control(
    ReplicationAckTracker& tracker,
    ClientID client_id,
    const dwe::core::ChannelMessage& message) noexcept {
    if (message.channel != dwe::core::ChannelId::Control)
        return ReplicationControlStatus::IgnoredWrongChannel;

    ReplicationControlMessage control;
    if (!ReplicationControlCodec::decode(message.data, control))
        return ReplicationControlStatus::Malformed;

    switch (control.kind) {
        case ReplicationControlKind::Acknowledgement:
            return tracker.acknowledge(client_id, control)
                ? ReplicationControlStatus::Acknowledged
                : ReplicationControlStatus::Rejected;
        case ReplicationControlKind::ResyncRequest:
            return tracker.request_resync(client_id, control)
                ? ReplicationControlStatus::ResyncRequested
                : ReplicationControlStatus::Rejected;
    }
    return ReplicationControlStatus::Malformed;
}

} // namespace dwe::world
