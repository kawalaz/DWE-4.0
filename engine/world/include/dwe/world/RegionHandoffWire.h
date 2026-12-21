#pragma once

#include "dwe/core/Packet.h"
#include "dwe/world/AuthenticatedServerTransport.h"
#include "dwe/network/Server.h"
#include "dwe/world/RegionStateTransfer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dwe::world {

// Handoff frames are application messages carried on DWEP's authenticated, reliable-ordered
// WorldSync channel. This codec is not a security boundary: the host must bind each DWEP session
// to a server identity only after authenticating that server through a trusted credential system.
enum class RegionHandoffMessageKind : std::uint8_t {
    Manifest = 1,
    SnapshotChunk = 2,
    FinalDelta = 3,
    Ack = 4,
    Nack = 5,
    Abort = 6,
    Status = 7,
    FinalDeltaChunk = 8
};

struct RegionHandoffWireLimits {
    std::size_t max_frame_bytes{dwe::core::kMaxChannelDataSize};
    std::size_t max_chunk_bytes{1024};
    std::size_t max_payload_bytes{4u * 1024u * 1024u};
    std::size_t max_entities{65536};
    std::size_t max_chunks{4096};
};

struct RegionHandoffWireMessage {
    RegionHandoffMessageKind kind{RegionHandoffMessageKind::Status};
    std::uint64_t transfer_id{0};
    ServerID sender{};
    ServerID target{};
    RegionID region{};
    std::uint64_t source_epoch{0};
    std::uint64_t message_sequence{0};
    // Kind-specific, strictly validated payload. See encode/decode helpers below.
    std::vector<std::uint8_t> payload;
};

namespace region_handoff_wire_detail {
inline constexpr std::uint32_t kMagic = 0x44574854; // DWHT
inline constexpr std::uint8_t kVersion = 1;
inline constexpr std::size_t kHeaderBytes = 60;

inline void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(std::uint8_t(v >> shift));
}
inline void put_u64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int shift = 56; shift >= 0; shift -= 8) out.push_back(std::uint8_t(v >> shift));
}
inline bool get_u32(std::span<const std::uint8_t> in, std::size_t& p, std::uint32_t& v) {
    if (p > in.size() || in.size() - p < 4) return false;
    v = 0; for (int i = 0; i < 4; ++i) v = (v << 8) | in[p++];
    return true;
}
inline bool get_u64(std::span<const std::uint8_t> in, std::size_t& p, std::uint64_t& v) {
    if (p > in.size() || in.size() - p < 8) return false;
    v = 0; for (int i = 0; i < 8; ++i) v = (v << 8) | in[p++];
    return true;
}
inline bool valid_payload(RegionHandoffMessageKind kind, std::span<const std::uint8_t> p,
                          const RegionHandoffWireLimits& limits) {
    std::size_t pos = 0;
    std::uint32_t a{}, b{}, c{};
    std::uint64_t x{}, y{};
    switch (kind) {
    case RegionHandoffMessageKind::Manifest: {
        if (p.size() != 28 || !get_u64(p, pos, x) || x == 0 ||
            !get_u64(p, pos, y) || !get_u32(p, pos, a) || a > limits.max_entities ||
            !get_u32(p, pos, b) || b == 0 || b > limits.max_payload_bytes ||
            !get_u32(p, pos, c) || c == 0 || c > limits.max_chunks ||
            c != (b - 1) / limits.max_chunk_bytes + 1) return false;
        (void)y; // checksum is validated by the snapshot receiver after reassembly.
        return true;
    }
    case RegionHandoffMessageKind::SnapshotChunk:
        if (p.size() < 5 || p.size() > limits.max_chunk_bytes + 4) return false;
        return get_u32(p, pos, a) && a < limits.max_chunks;
    case RegionHandoffMessageKind::FinalDelta:
        return p.size() >= 9 && p.size() <= limits.max_frame_bytes - kHeaderBytes &&
               get_u64(p, pos, x) && x != 0;
    case RegionHandoffMessageKind::FinalDeltaChunk: {
        if (p.size() < 21 || p.size() > limits.max_chunk_bytes + 20 ||
            !get_u64(p, pos, x) || x == 0 ||
            !get_u32(p, pos, a) || !get_u32(p, pos, b) ||
            !get_u32(p, pos, c) || c == 0 || c > limits.max_chunks ||
            a >= c || b == 0 || b > limits.max_payload_bytes ||
            c != (b - 1) / limits.max_chunk_bytes + 1)
            return false;
        const auto offset = std::size_t(a) * limits.max_chunk_bytes;
        const auto expected = std::min(limits.max_chunk_bytes, std::size_t(b) - offset);
        return p.size() - pos == expected;
    }
    case RegionHandoffMessageKind::Ack:
    case RegionHandoffMessageKind::Nack:
        return p.size() == 9 && get_u64(p, pos, x) && x != 0 && p[8] <= 7;
    case RegionHandoffMessageKind::Abort:
        return p.size() == 1 && p[0] <= 7;
    case RegionHandoffMessageKind::Status:
        if (p.size() != 9 || p[0] > 10) return false;
        pos = 1;
        return get_u64(p, pos, x) && x != 0;
    }
    return false;
}
} // namespace region_handoff_wire_detail


struct RegionHandoffSequenceReason {
    std::uint64_t sequence{0};
    std::uint8_t reason{0};
};
struct RegionHandoffStatusPayload {
    std::uint8_t phase{0};
    std::uint64_t last_sequence{0};
};
struct RegionHandoffAbortPayload {
    std::uint8_t reason{0};
};

// Typed payload helpers keep host callbacks from duplicating byte offsets and endian rules.
// The numeric reason/phase values remain host-defined protocol codes (0..7 / 0..10).
class RegionHandoffControlPayloadCodec {
public:
    static std::vector<std::uint8_t> encode_sequence_reason(
        std::uint64_t sequence, std::uint8_t reason) {
        if (sequence == 0 || reason > 7) return {};
        std::vector<std::uint8_t> out;
        out.reserve(9);
        region_handoff_wire_detail::put_u64(out, sequence);
        out.push_back(reason);
        return out;
    }
    static std::optional<RegionHandoffSequenceReason> decode_sequence_reason(
        std::span<const std::uint8_t> payload) {
        if (payload.size() != 9 || payload[8] > 7) return std::nullopt;
        std::size_t pos = 0;
        std::uint64_t sequence = 0;
        if (!region_handoff_wire_detail::get_u64(payload, pos, sequence) || sequence == 0)
            return std::nullopt;
        return RegionHandoffSequenceReason{sequence, payload[8]};
    }
    static std::vector<std::uint8_t> encode_status(std::uint8_t phase,
                                                   std::uint64_t last_sequence) {
        if (phase > 10 || last_sequence == 0) return {};
        std::vector<std::uint8_t> out;
        out.reserve(9);
        out.push_back(phase);
        region_handoff_wire_detail::put_u64(out, last_sequence);
        return out;
    }
    static std::optional<RegionHandoffStatusPayload> decode_status(
        std::span<const std::uint8_t> payload) {
        if (payload.size() != 9 || payload[0] > 10) return std::nullopt;
        std::size_t pos = 1;
        std::uint64_t sequence = 0;
        if (!region_handoff_wire_detail::get_u64(payload, pos, sequence) || sequence == 0)
            return std::nullopt;
        return RegionHandoffStatusPayload{payload[0], sequence};
    }
    static std::vector<std::uint8_t> encode_abort(std::uint8_t reason) {
        if (reason > 7) return {};
        return {reason};
    }
    static std::optional<RegionHandoffAbortPayload> decode_abort(
        std::span<const std::uint8_t> payload) {
        if (payload.size() != 1 || payload[0] > 7) return std::nullopt;
        return RegionHandoffAbortPayload{payload[0]};
    }
};

class RegionHandoffWireCodec {
public:
    static std::optional<std::vector<std::uint8_t>> encode(
        const RegionHandoffWireMessage& m, const RegionHandoffWireLimits& limits = {}) {
        using namespace region_handoff_wire_detail;
        if (!m.transfer_id || !m.sender || !m.target || m.sender == m.target ||
            !m.region || !m.source_epoch || !m.message_sequence ||
            limits.max_frame_bytes < kHeaderBytes ||
            limits.max_frame_bytes > dwe::core::kMaxChannelDataSize ||
            limits.max_chunk_bytes == 0 || limits.max_payload_bytes == 0 || limits.max_entities == 0 ||
            limits.max_chunks == 0 || m.payload.size() > limits.max_payload_bytes ||
            !valid_payload(m.kind, m.payload, limits) ||
            m.payload.size() > limits.max_frame_bytes - kHeaderBytes ||
            m.payload.size() > std::numeric_limits<std::uint32_t>::max()) return std::nullopt;

        std::vector<std::uint8_t> out;
        out.reserve(kHeaderBytes + m.payload.size());
        put_u32(out, kMagic);
        out.push_back(kVersion);
        out.push_back(static_cast<std::uint8_t>(m.kind));
        out.push_back(0); out.push_back(0); // reserved flags
        put_u64(out, m.transfer_id);
        put_u64(out, m.sender.value);
        put_u64(out, m.target.value);
        put_u64(out, m.region.value);
        put_u64(out, m.source_epoch);
        put_u64(out, m.message_sequence);
        put_u32(out, static_cast<std::uint32_t>(m.payload.size()));
        out.insert(out.end(), m.payload.begin(), m.payload.end());
        return out;
    }

    static bool decode(std::span<const std::uint8_t> bytes, RegionHandoffWireMessage& out,
                       const RegionHandoffWireLimits& limits = {}) {
        using namespace region_handoff_wire_detail;
        if (limits.max_frame_bytes < kHeaderBytes ||
            limits.max_frame_bytes > dwe::core::kMaxChannelDataSize ||
            limits.max_chunk_bytes == 0 || limits.max_payload_bytes == 0 ||
            limits.max_entities == 0 || limits.max_chunks == 0 ||
            bytes.size() < kHeaderBytes || bytes.size() > limits.max_frame_bytes) return false;
        std::size_t p = 0;
        std::uint32_t magic{}, payload_size{};
        std::uint64_t transfer{}, sender{}, target{}, region{}, epoch{}, sequence{};
        if (!get_u32(bytes, p, magic) || magic != kMagic || p + 4 > bytes.size()) return false;
        const auto version = bytes[p++];
        const auto raw_kind = bytes[p++];
        const auto flags_a = bytes[p++], flags_b = bytes[p++];
        if (version != kVersion || raw_kind < 1 || raw_kind > 8 || flags_a || flags_b ||
            !get_u64(bytes, p, transfer) || !get_u64(bytes, p, sender) ||
            !get_u64(bytes, p, target) || !get_u64(bytes, p, region) ||
            !get_u64(bytes, p, epoch) || !get_u64(bytes, p, sequence) ||
            !get_u32(bytes, p, payload_size) || payload_size != bytes.size() - p ||
            !transfer || !sender || !target || sender == target || !region || !epoch || !sequence)
            return false;
        const auto kind = static_cast<RegionHandoffMessageKind>(raw_kind);
        const auto payload = bytes.subspan(p, payload_size);
        if (payload_size > limits.max_payload_bytes ||
            !valid_payload(kind, payload, limits)) return false;

        RegionHandoffWireMessage decoded;
        decoded.kind = kind;
        decoded.transfer_id = transfer;
        decoded.sender = {sender};
        decoded.target = {target};
        decoded.region = {region};
        decoded.source_epoch = epoch;
        decoded.message_sequence = sequence;
        decoded.payload.assign(payload.begin(), payload.end());
        out = std::move(decoded);
        return true;
    }
};

// Maps sessions to server identities only when a trusted transport adapter supplies a
// verified peer identity. Plain DWEP/UDP and player-authenticated sessions cannot be bound.
class RegionHandoffPeerDirectory {
public:
    explicit RegionHandoffPeerDirectory(ServerID local_server, std::size_t max_peers = 256)
        : local_server_(local_server), max_peers_(max_peers) {}

    bool bind_from_transport(dwe::core::SessionId session,
                             const IAuthenticatedServerTransport& transport) {
        const auto identity = transport.authenticated_peer(session);
        if (!identity || identity->session != session) return false;
        return bind_verified(identity->session, identity->server);
    }

    bool unbind(dwe::core::SessionId session) {
        auto it = sessions_.find(session);
        if (it == sessions_.end()) return false;
        peers_.erase(it->second.value);
        sessions_.erase(it);
        return true;
    }

    std::optional<ServerID> peer_for(dwe::core::SessionId session) const {
        auto it = sessions_.find(session);
        return it == sessions_.end() ? std::nullopt : std::optional<ServerID>(it->second);
    }

    bool validate_inbound(dwe::core::SessionId session,
                          const RegionHandoffWireMessage& message) const {
        const auto peer = peer_for(session);
        return peer && message.sender == *peer && message.target == local_server_;
    }

    bool send(dwe::network::Server& server, dwe::core::SessionId session,
              const RegionHandoffWireMessage& message,
              const RegionHandoffWireLimits& limits = {}) const {
        const auto peer = peer_for(session);
        if (!peer || message.sender != local_server_ || message.target != *peer) return false;
        auto frame = RegionHandoffWireCodec::encode(message, limits);
        if (!frame) return false;
        return server.send(session, dwe::core::ChannelId::WorldSync,
                           std::span<const std::uint8_t>(frame->data(), frame->size())) ==
               dwe::network::SendStatus::Ok;
    }

    ServerID local_server() const noexcept { return local_server_; }
    std::size_t size() const noexcept { return sessions_.size(); }

private:
    bool bind_verified(dwe::core::SessionId session, ServerID peer) {
        if (!local_server_ || !session || !peer || peer == local_server_ ||
            max_peers_ == 0 || sessions_.size() >= max_peers_ ||
            sessions_.contains(session) || peers_.contains(peer.value)) return false;
        sessions_.emplace(session, peer);
        peers_.emplace(peer.value, session);
        return true;
    }

    ServerID local_server_{};
    std::size_t max_peers_{256};
    std::unordered_map<dwe::core::SessionId, ServerID> sessions_;
    std::unordered_map<std::uint64_t, dwe::core::SessionId> peers_;
};

} // namespace dwe::world
