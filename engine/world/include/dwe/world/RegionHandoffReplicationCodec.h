#pragma once

#include "dwe/world/RegionHandoffWire.h"

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dwe::world {

struct RegionHandoffReplicationLimits {
    std::size_t max_entities{65536};
    std::size_t max_despawns{65536};
    std::size_t max_payload_bytes{4u * 1024u * 1024u};
};

namespace region_handoff_replication_detail {
inline constexpr std::uint32_t kMagic = 0x44575244; // DWRD
inline constexpr std::uint8_t kVersion = 1;

inline void put_u16(std::vector<std::uint8_t>& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value));
}
inline void put_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(value >> shift));
}
inline void put_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(value >> shift));
}
inline void put_double(std::vector<std::uint8_t>& out, double value) {
    put_u64(out, std::bit_cast<std::uint64_t>(value));
}
inline bool get_u16(std::span<const std::uint8_t> in, std::size_t& pos, std::uint16_t& value) {
    if (pos > in.size() || in.size() - pos < 2) return false;
    value = static_cast<std::uint16_t>((std::uint16_t(in[pos]) << 8) | in[pos + 1]);
    pos += 2;
    return true;
}
inline bool get_u32(std::span<const std::uint8_t> in, std::size_t& pos, std::uint32_t& value) {
    if (pos > in.size() || in.size() - pos < 4) return false;
    value = 0;
    for (int i = 0; i < 4; ++i) value = (value << 8) | in[pos++];
    return true;
}
inline bool get_u64(std::span<const std::uint8_t> in, std::size_t& pos, std::uint64_t& value) {
    if (pos > in.size() || in.size() - pos < 8) return false;
    value = 0;
    for (int i = 0; i < 8; ++i) value = (value << 8) | in[pos++];
    return true;
}
inline bool get_double(std::span<const std::uint8_t> in, std::size_t& pos, double& value) {
    std::uint64_t bits{};
    if (!get_u64(in, pos, bits)) return false;
    value = std::bit_cast<double>(bits);
    return std::isfinite(value);
}
inline bool valid_type(EntityType type) noexcept {
    const auto value = static_cast<std::uint16_t>(type);
    return value >= static_cast<std::uint16_t>(EntityType::Player) &&
           value <= static_cast<std::uint16_t>(EntityType::Vehicle);
}
inline bool valid_state(const EntityState& state) noexcept {
    return state.revision != 0 &&
           static_cast<std::uint8_t>(state.lifecycle) <=
               static_cast<std::uint8_t>(EntityLifecycle::Destroyed) &&
           std::isfinite(state.position.x) && std::isfinite(state.position.y) &&
           std::isfinite(state.position.z) && std::isfinite(state.velocity.x) &&
           std::isfinite(state.velocity.y) && std::isfinite(state.velocity.z);
}
} // namespace region_handoff_replication_detail

// Encodes only replication deltas. The outer DWHT FinalDelta envelope carries the
// transfer identity and repeats the delta sequence in its first eight payload bytes.
class RegionHandoffReplicationCodec {
public:
    static std::optional<std::vector<std::uint8_t>> encode_delta(
        const ReplicationBatch& batch, const RegionHandoffReplicationLimits& limits = {}) {
        using namespace region_handoff_replication_detail;
        if (batch.kind != ReplicationKind::Delta || batch.sequence == 0 ||
            batch.entities.size() > limits.max_entities ||
            batch.despawns.size() > limits.max_despawns ||
            batch.entities.size() > std::numeric_limits<std::uint32_t>::max() ||
            batch.despawns.size() > std::numeric_limits<std::uint32_t>::max() ||
            batch.despawns.size() > std::numeric_limits<std::size_t>::max() -
                                        batch.entities.size() ||
            limits.max_payload_bytes < 16)
            return std::nullopt;

        constexpr std::size_t entity_bytes = 8 + 2 + 1 + 8 + 8 * 6;
        constexpr std::size_t despawn_bytes = 8;
        if (batch.entities.size() > (limits.max_payload_bytes - 16) / entity_bytes)
            return std::nullopt;
        const auto used = 16 + batch.entities.size() * entity_bytes;
        if (batch.despawns.size() > (limits.max_payload_bytes - used) / despawn_bytes)
            return std::nullopt;

        std::unordered_set<std::uint64_t> ids;
        ids.reserve(batch.entities.size() + batch.despawns.size());
        std::vector<std::uint8_t> out;
        out.reserve(used + batch.despawns.size() * despawn_bytes);
        put_u32(out, kMagic);
        out.push_back(kVersion);
        out.push_back(0);
        put_u16(out, 0);
        put_u32(out, static_cast<std::uint32_t>(batch.entities.size()));
        put_u32(out, static_cast<std::uint32_t>(batch.despawns.size()));

        for (const auto& entity : batch.entities) {
            if (!entity.id || !valid_type(entity.type) || !valid_state(entity.state) ||
                !ids.insert(entity.id.value).second) return std::nullopt;
            put_u64(out, entity.id.value);
            put_u16(out, static_cast<std::uint16_t>(entity.type));
            out.push_back(static_cast<std::uint8_t>(entity.state.lifecycle));
            put_u64(out, entity.state.revision);
            put_double(out, entity.state.position.x);
            put_double(out, entity.state.position.y);
            put_double(out, entity.state.position.z);
            put_double(out, entity.state.velocity.x);
            put_double(out, entity.state.velocity.y);
            put_double(out, entity.state.velocity.z);
        }
        for (const auto id : batch.despawns) {
            if (!id || !ids.insert(id.value).second) return std::nullopt;
            put_u64(out, id.value);
        }
        if (out.size() > limits.max_payload_bytes) return std::nullopt;
        return out;
    }

    static std::optional<std::vector<std::uint8_t>> encode_final_delta_payload(
        const ReplicationBatch& batch, const RegionHandoffReplicationLimits& limits = {}) {
        auto encoded = encode_delta(batch, limits);
        if (!encoded) return std::nullopt;
        std::vector<std::uint8_t> payload;
        payload.reserve(8 + encoded->size());
        for (int shift = 56; shift >= 0; shift -= 8)
            payload.push_back(static_cast<std::uint8_t>(batch.sequence >> shift));
        payload.insert(payload.end(), encoded->begin(), encoded->end());
        if (payload.size() > dwe::core::kMaxChannelDataSize -
                                 region_handoff_wire_detail::kHeaderBytes)
            return std::nullopt;
        return payload;
    }

    static bool decode_final_delta_payload(
        std::span<const std::uint8_t> payload, ReplicationBatch& out,
        const RegionHandoffReplicationLimits& limits = {}) {
        if (payload.size() < 9 ||
            payload.size() > dwe::core::kMaxChannelDataSize -
                                 region_handoff_wire_detail::kHeaderBytes)
            return false;
        std::uint64_t sequence = 0;
        for (std::size_t i = 0; i < 8; ++i)
            sequence = (sequence << 8) | payload[i];
        return decode_delta(payload.subspan(8), sequence, out, limits);
    }

    static bool decode_delta(std::span<const std::uint8_t> bytes, std::uint64_t sequence,
                             ReplicationBatch& out,
                             const RegionHandoffReplicationLimits& limits = {}) {
        using namespace region_handoff_replication_detail;
        if (sequence == 0 || bytes.size() < 16 || bytes.size() > limits.max_payload_bytes)
            return false;
        std::size_t pos = 0;
        std::uint32_t magic{}, entity_count{}, despawn_count{};
        std::uint16_t reserved{};
        if (!get_u32(bytes, pos, magic) || pos + 4 > bytes.size()) return false;
        const auto version = bytes[pos++];
        const auto reserved8 = bytes[pos++];
        if (!get_u16(bytes, pos, reserved) || !get_u32(bytes, pos, entity_count) ||
            !get_u32(bytes, pos, despawn_count) || magic != kMagic || version != kVersion ||
            reserved8 != 0 || reserved != 0 || entity_count > limits.max_entities ||
            despawn_count > limits.max_despawns ||
            despawn_count > std::numeric_limits<std::size_t>::max() - entity_count)
            return false;

        constexpr std::size_t entity_bytes = 8 + 2 + 1 + 8 + 8 * 6;
        constexpr std::size_t despawn_bytes = 8;
        if (entity_count > (bytes.size() - pos) / entity_bytes) return false;
        const auto entity_size = std::size_t(entity_count) * entity_bytes;
        if (despawn_count > (bytes.size() - pos - entity_size) / despawn_bytes ||
            bytes.size() - pos != entity_size + std::size_t(despawn_count) * despawn_bytes)
            return false;

        ReplicationBatch decoded;
        decoded.kind = ReplicationKind::Delta;
        decoded.sequence = sequence;
        decoded.entities.reserve(entity_count);
        decoded.despawns.reserve(despawn_count);
        std::unordered_set<std::uint64_t> ids;
        ids.reserve(std::size_t(entity_count) + despawn_count);
        for (std::uint32_t i = 0; i < entity_count; ++i) {
            ReplicatedEntity entity;
            std::uint16_t type{};
            std::uint8_t lifecycle{};
            if (!get_u64(bytes, pos, entity.id.value) || !get_u16(bytes, pos, type) ||
                pos >= bytes.size()) return false;
            lifecycle = bytes[pos++];
            if (!get_u64(bytes, pos, entity.state.revision) ||
                !get_double(bytes, pos, entity.state.position.x) ||
                !get_double(bytes, pos, entity.state.position.y) ||
                !get_double(bytes, pos, entity.state.position.z) ||
                !get_double(bytes, pos, entity.state.velocity.x) ||
                !get_double(bytes, pos, entity.state.velocity.y) ||
                !get_double(bytes, pos, entity.state.velocity.z)) return false;
            entity.type = static_cast<EntityType>(type);
            entity.state.lifecycle = static_cast<EntityLifecycle>(lifecycle);
            if (!entity.id || !valid_type(entity.type) || !valid_state(entity.state) ||
                !ids.insert(entity.id.value).second) return false;
            decoded.entities.push_back(entity);
        }
        for (std::uint32_t i = 0; i < despawn_count; ++i) {
            EntityID id;
            if (!get_u64(bytes, pos, id.value) || !id || !ids.insert(id.value).second)
                return false;
            decoded.despawns.push_back(id);
        }
        if (pos != bytes.size()) return false;
        decoded.estimated_bytes = bytes.size();
        out = std::move(decoded);
        return true;
    }
};

} // namespace dwe::world
