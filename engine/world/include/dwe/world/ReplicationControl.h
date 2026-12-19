#pragma once

#include <cstddef>
#include <cstdint>
#include "dwe/world/WorldReplication.h"

#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace dwe::world {

inline constexpr std::uint32_t kReplicationControlMagic = 0x44575241; // "DWRA"
inline constexpr std::uint8_t kReplicationControlVersion = 1;
inline constexpr std::size_t kReplicationControlWireSize = 14;

enum class ReplicationControlKind : std::uint8_t {
    Acknowledgement = 1,
    ResyncRequest = 2,
};

struct ReplicationControlMessage {
    ReplicationControlKind kind{ReplicationControlKind::Acknowledgement};
    std::uint64_t sequence{0};
};

class ReplicationControlCodec {
public:
    static std::vector<std::uint8_t> encode(const ReplicationControlMessage& message) {
        if (message.sequence == 0 ||
            (message.kind != ReplicationControlKind::Acknowledgement &&
             message.kind != ReplicationControlKind::ResyncRequest)) {
            throw std::invalid_argument("invalid replication control message");
        }

        std::vector<std::uint8_t> wire;
        wire.reserve(kReplicationControlWireSize);
        write_u32(wire, kReplicationControlMagic);
        wire.push_back(kReplicationControlVersion);
        wire.push_back(static_cast<std::uint8_t>(message.kind));
        write_u64(wire, message.sequence);
        return wire;
    }

    static bool decode(const std::vector<std::uint8_t>& wire,
                       ReplicationControlMessage& message) noexcept {
        if (wire.size() != kReplicationControlWireSize) return false;
        std::size_t offset = 0;
        std::uint32_t magic = 0;
        if (!read_u32(wire, offset, magic) || magic != kReplicationControlMagic ||
            wire[offset++] != kReplicationControlVersion) return false;

        const auto kind = wire[offset++];
        if (kind != static_cast<std::uint8_t>(ReplicationControlKind::Acknowledgement) &&
            kind != static_cast<std::uint8_t>(ReplicationControlKind::ResyncRequest)) return false;

        std::uint64_t sequence = 0;
        if (!read_u64(wire, offset, sequence) || sequence == 0) return false;
        message = {static_cast<ReplicationControlKind>(kind), sequence};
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
    };
    std::unordered_map<std::uint64_t, ClientState> clients_;

public:
    bool add_client(ClientID client_id) {
        if (!client_id) return false;
        return clients_.emplace(client_id.value, ClientState{}).second;
    }

    bool remove_client(std::uint64_t client_id) {
        return clients_.erase(client_id.value) != 0;
    }

    bool note_sent(std::uint64_t client_id, std::uint64_t sequence, bool snapshot) {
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

    bool acknowledge(std::uint64_t client_id, std::uint64_t sequence) {
        auto it = clients_.find(client_id);
        if (it == clients_.end() || sequence == 0 ||
            sequence > it->second.highest_sent ||
            sequence < it->second.last_acknowledged) return false;
        auto& state = it->second;
        state.last_acknowledged = sequence;
        if (state.snapshot_sequence != 0 && sequence >= state.snapshot_sequence)
            state.snapshot_required = false;
        return true;
    }

    bool request_resync(std::uint64_t client_id, std::uint64_t expected_sequence) {
        auto it = clients_.find(client_id);
        if (it == clients_.end() || expected_sequence == 0 ||
            expected_sequence > it->second.highest_sent + (it->second.highest_sent != std::numeric_limits<std::uint64_t>::max()))
            return false;
        it->second.snapshot_required = true;
        return true;
    }

    bool snapshot_required(std::uint64_t client_id) const noexcept {
        auto it = clients_.find(client_id);
        return it == clients_.end() || it->second.snapshot_required;
    }

    std::uint64_t last_acknowledged(std::uint64_t client_id) const noexcept {
        auto it = clients_.find(client_id);
        return it == clients_.end() ? 0 : it->second.last_acknowledged;
    }
};

} // namespace dwe::world
