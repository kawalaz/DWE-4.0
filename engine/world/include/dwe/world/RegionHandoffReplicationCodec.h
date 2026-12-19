#pragma once

#include "dwe/world/RegionHandoffWire.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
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


// A FinalDeltaChunk payload is: delta sequence (u64), chunk index (u32),
// chunk count (u32), total encoded delta bytes (u32), then one bounded slice.
// Every non-final slice is exactly max_chunk_bytes; this makes offsets
// deterministic and permits out-of-order arrival without per-chunk offsets.
struct RegionHandoffFinalDeltaAssemblyLimits {
    std::size_t max_active_transfers{256};
    std::size_t max_buffered_bytes{16u * 1024u * 1024u};
    std::size_t max_buffered_bytes_per_peer{4u * 1024u * 1024u};
    std::chrono::milliseconds timeout{10000};
};

enum class RegionHandoffFinalDeltaAssemblyStatus : std::uint8_t {
    Rejected,
    Accepted,
    Complete
};

struct RegionHandoffFinalDeltaAssemblyResult {
    RegionHandoffFinalDeltaAssemblyStatus status{
        RegionHandoffFinalDeltaAssemblyStatus::Rejected};
    std::uint64_t delta_sequence{0};
    std::vector<std::uint8_t> encoded_delta;
};

class RegionHandoffFinalDeltaChunkCodec {
public:
    static std::optional<std::vector<std::vector<std::uint8_t>>> encode(
        const ReplicationBatch& batch,
        const RegionHandoffWireLimits& wire_limits = {},
        const RegionHandoffReplicationLimits& replication_limits = {}) {
        if (wire_limits.max_chunk_bytes == 0 ||
            wire_limits.max_frame_bytes < region_handoff_wire_detail::kHeaderBytes + 21 ||
            wire_limits.max_chunk_bytes >
                wire_limits.max_frame_bytes - region_handoff_wire_detail::kHeaderBytes - 20)
            return std::nullopt;
        auto encoded = RegionHandoffReplicationCodec::encode_delta(batch, replication_limits);
        if (!encoded || encoded->empty() || encoded->size() > wire_limits.max_payload_bytes ||
            encoded->size() > std::numeric_limits<std::uint32_t>::max())
            return std::nullopt;
        const auto count = (encoded->size() - 1) / wire_limits.max_chunk_bytes + 1;
        if (count == 0 || count > wire_limits.max_chunks ||
            count > std::numeric_limits<std::uint32_t>::max())
            return std::nullopt;

        std::vector<std::vector<std::uint8_t>> chunks;
        chunks.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
            const auto offset = index * wire_limits.max_chunk_bytes;
            const auto length = std::min(wire_limits.max_chunk_bytes, encoded->size() - offset);
            std::vector<std::uint8_t> payload;
            payload.reserve(20 + length);
            append_u64(payload, batch.sequence);
            append_u32(payload, static_cast<std::uint32_t>(index));
            append_u32(payload, static_cast<std::uint32_t>(count));
            append_u32(payload, static_cast<std::uint32_t>(encoded->size()));
            payload.insert(payload.end(), encoded->begin() + offset,
                           encoded->begin() + offset + length);
            chunks.push_back(std::move(payload));
        }
        return chunks;
    }

private:
    static void append_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
        for (int shift = 24; shift >= 0; shift -= 8)
            out.push_back(static_cast<std::uint8_t>(value >> shift));
    }
    static void append_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
        for (int shift = 56; shift >= 0; shift -= 8)
            out.push_back(static_cast<std::uint8_t>(value >> shift));
    }
};

class RegionHandoffFinalDeltaAssembler {
public:
    using Clock = std::chrono::steady_clock;

    explicit RegionHandoffFinalDeltaAssembler(
        RegionHandoffFinalDeltaAssemblyLimits limits = {},
        RegionHandoffWireLimits wire_limits = {})
        : limits_(limits), wire_limits_(wire_limits) {
        if (limits_.max_active_transfers == 0 || limits_.max_buffered_bytes == 0 ||
            limits_.max_buffered_bytes_per_peer == 0 || limits_.timeout.count() <= 0 ||
            wire_limits_.max_chunk_bytes == 0 || wire_limits_.max_payload_bytes == 0 ||
            wire_limits_.max_chunks == 0)
            throw std::invalid_argument("invalid final-delta assembler limits");
    }

    RegionHandoffFinalDeltaAssemblyResult accept(
        dwe::core::SessionId session, const RegionHandoffWireMessage& message,
        Clock::time_point now = Clock::now()) {
        using Status = RegionHandoffFinalDeltaAssemblyStatus;
        if (!session || message.kind != RegionHandoffMessageKind::FinalDeltaChunk ||
            !message.transfer_id || !message.sender || !message.target ||
            !message.region || !message.source_epoch || !message.message_sequence ||
            message.payload.size() < 21)
            return {};

        std::size_t pos = 0;
        std::uint64_t sequence{};
        std::uint32_t index{}, count{}, total{};
        if (!read_u64(message.payload, pos, sequence) || sequence == 0 ||
            !read_u32(message.payload, pos, index) ||
            !read_u32(message.payload, pos, count) ||
            !read_u32(message.payload, pos, total) || count == 0 ||
            count > wire_limits_.max_chunks || index >= count || total == 0 ||
            total > wire_limits_.max_payload_bytes ||
            count != (std::size_t(total) - 1) / wire_limits_.max_chunk_bytes + 1)
            return {};

        const auto offset = std::size_t(index) * wire_limits_.max_chunk_bytes;
        const auto expected = std::min(wire_limits_.max_chunk_bytes,
                                       std::size_t(total) - offset);
        if (message.payload.size() - pos != expected) return {};

        const Key key{session, message.transfer_id};
        auto it = assemblies_.find(key);
        if (it == assemblies_.end()) {
            const auto peer_bytes = buffered_for(session);
            if (assemblies_.size() >= limits_.max_active_transfers ||
                total > limits_.max_buffered_bytes -
                    std::min(limits_.max_buffered_bytes, buffered_bytes_) ||
                total > limits_.max_buffered_bytes_per_peer -
                    std::min(limits_.max_buffered_bytes_per_peer, peer_bytes))
                return {};
            Assembly assembly;
            assembly.sender = message.sender;
            assembly.target = message.target;
            assembly.region = message.region;
            assembly.source_epoch = message.source_epoch;
            assembly.delta_sequence = sequence;
            assembly.chunk_count = count;
            assembly.total_bytes = total;
            assembly.bytes.resize(total);
            assembly.received.assign(count, false);
            assembly.deadline = now + limits_.timeout;
            it = assemblies_.emplace(key, std::move(assembly)).first;
            buffered_bytes_ += total;
            peer_buffered_bytes_[session] += total;
        }

        auto& assembly = it->second;
        if (assembly.sender != message.sender || assembly.target != message.target ||
            assembly.region != message.region || assembly.source_epoch != message.source_epoch ||
            assembly.delta_sequence != sequence || assembly.chunk_count != count ||
            assembly.total_bytes != total || assembly.received[index])
            return {};

        std::copy(message.payload.begin() + pos, message.payload.end(),
                  assembly.bytes.begin() + offset);
        assembly.received[index] = true;
        ++assembly.received_count;
        assembly.deadline = now + limits_.timeout;
        if (assembly.received_count != assembly.chunk_count)
            return {Status::Accepted, sequence, {}};

        auto complete = std::move(assembly.bytes);
        release(session, total);
        assemblies_.erase(it);
        return {Status::Complete, sequence, std::move(complete)};
    }

    std::size_t expire(Clock::time_point now = Clock::now()) {
        std::size_t removed = 0;
        for (auto it = assemblies_.begin(); it != assemblies_.end();) {
            if (now < it->second.deadline) {
                ++it;
                continue;
            }
            const auto session = it->first.first;
            const auto bytes = it->second.total_bytes;
            release(session, bytes);
            it = assemblies_.erase(it);
            ++removed;
        }
        return removed;
    }

    void clear_session(dwe::core::SessionId session) {
        for (auto it = assemblies_.begin(); it != assemblies_.end();) {
            if (it->first.first != session) {
                ++it;
                continue;
            }
            const auto bytes = it->second.total_bytes;
            release(session, bytes);
            it = assemblies_.erase(it);
        }
    }

    std::size_t active_transfers() const noexcept { return assemblies_.size(); }
    std::size_t buffered_bytes() const noexcept { return buffered_bytes_; }
    std::size_t buffered_bytes_for(dwe::core::SessionId session) const noexcept {
        return buffered_for(session);
    }

private:
    struct KeyLess {
        bool operator()(const std::pair<dwe::core::SessionId, std::uint64_t>& a,
                        const std::pair<dwe::core::SessionId, std::uint64_t>& b) const noexcept {
            if (a.first != b.first) return a.first < b.first;
            return a.second < b.second;
        }
    };
    using Key = std::pair<dwe::core::SessionId, std::uint64_t>;
    struct Assembly {
        ServerID sender{};
        ServerID target{};
        RegionID region{};
        std::uint64_t source_epoch{0};
        std::uint64_t delta_sequence{0};
        std::uint32_t chunk_count{0};
        std::uint32_t received_count{0};
        std::size_t total_bytes{0};
        std::vector<std::uint8_t> bytes;
        std::vector<bool> received;
        Clock::time_point deadline{};
    };

    static bool read_u32(const std::vector<std::uint8_t>& in, std::size_t& pos,
                         std::uint32_t& value) {
        if (pos > in.size() || in.size() - pos < 4) return false;
        value = 0;
        for (int i = 0; i < 4; ++i) value = (value << 8) | in[pos++];
        return true;
    }
    static bool read_u64(const std::vector<std::uint8_t>& in, std::size_t& pos,
                         std::uint64_t& value) {
        if (pos > in.size() || in.size() - pos < 8) return false;
        value = 0;
        for (int i = 0; i < 8; ++i) value = (value << 8) | in[pos++];
        return true;
    }
    std::size_t buffered_for(dwe::core::SessionId session) const noexcept {
        const auto it = peer_buffered_bytes_.find(session);
        return it == peer_buffered_bytes_.end() ? 0 : it->second;
    }
    void release(dwe::core::SessionId session, std::size_t bytes) noexcept {
        buffered_bytes_ -= std::min(buffered_bytes_, bytes);
        auto it = peer_buffered_bytes_.find(session);
        if (it != peer_buffered_bytes_.end()) {
            it->second -= std::min(it->second, bytes);
            if (it->second == 0) peer_buffered_bytes_.erase(it);
        }
    }

    RegionHandoffFinalDeltaAssemblyLimits limits_;
    RegionHandoffWireLimits wire_limits_;
    std::map<Key, Assembly, KeyLess> assemblies_;
    std::map<dwe::core::SessionId, std::size_t> peer_buffered_bytes_;
    std::size_t buffered_bytes_{0};
};

} // namespace dwe::world
