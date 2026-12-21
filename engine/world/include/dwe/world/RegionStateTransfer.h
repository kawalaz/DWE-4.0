#pragma once

#include "dwe/world/WorldReplication.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <unordered_set>
#include <utility>
#include <vector>

namespace dwe::world {

struct RegionStateTransferLimits {
    std::size_t max_entities{65536};
    std::size_t max_payload_bytes{4u * 1024u * 1024u};
    std::size_t max_chunks{4096};
    std::size_t max_chunk_bytes{1024};
    std::chrono::milliseconds timeout{5000};
};

struct RegionStateSnapshot {
    RegionID region{};
    ServerID source{};
    std::uint64_t source_epoch{0};
    std::uint64_t sequence{0};
    std::vector<Entity> entities;
};

struct RegionStateTransferManifest {
    RegionID region{};
    ServerID source{};
    ServerID target{};
    std::uint64_t source_epoch{0};
    std::uint64_t sequence{0};
    std::uint64_t checksum{0};
    std::size_t entity_count{0};
    std::size_t payload_bytes{0};
    std::size_t chunk_count{0};
};

enum class RegionTransferChunkStatus : std::uint8_t {
    Accepted, Duplicate, Complete, Rejected, ConflictingDuplicate, Expired
};

namespace region_transfer_detail {
inline constexpr std::uint32_t kMagic = 0x44575253; // DWRS
inline constexpr std::uint8_t kVersion = 1;

inline void put_u8(std::vector<std::uint8_t>& out, std::uint8_t value) {
    out.push_back(value);
}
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
inline bool get_u8(std::span<const std::uint8_t> in, std::size_t& pos, std::uint8_t& value) {
    if (pos >= in.size()) return false;
    value = in[pos++];
    return true;
}
inline bool get_u16(std::span<const std::uint8_t> in, std::size_t& pos, std::uint16_t& value) {
    if (in.size() - pos < 2) return false;
    value = static_cast<std::uint16_t>((std::uint16_t(in[pos]) << 8) | in[pos + 1]);
    pos += 2;
    return true;
}
inline bool get_u32(std::span<const std::uint8_t> in, std::size_t& pos, std::uint32_t& value) {
    if (in.size() - pos < 4) return false;
    value = 0;
    for (int i = 0; i < 4; ++i) value = (value << 8) | in[pos++];
    return true;
}
inline bool get_u64(std::span<const std::uint8_t> in, std::size_t& pos, std::uint64_t& value) {
    if (in.size() - pos < 8) return false;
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
inline std::uint64_t checksum(std::span<const std::uint8_t> bytes) noexcept {
    // FNV-1a detects accidental corruption; it is not an authentication mechanism.
    std::uint64_t hash = 14695981039346656037ull;
    for (auto byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ull;
    }
    return hash;
}
inline bool valid_entity(const Entity& entity, RegionID region) noexcept {
    const auto type = static_cast<std::uint16_t>(entity.type);
    const auto lifecycle = static_cast<std::uint8_t>(entity.state.lifecycle);
    return entity.id && entity.region == region && entity.state.revision != 0 &&
           type >= static_cast<std::uint16_t>(EntityType::Player) &&
           type <= static_cast<std::uint16_t>(EntityType::Vehicle) &&
           lifecycle <= static_cast<std::uint8_t>(EntityLifecycle::Destroyed) &&
           std::isfinite(entity.state.position.x) &&
           std::isfinite(entity.state.position.y) &&
           std::isfinite(entity.state.position.z) &&
           std::isfinite(entity.state.velocity.x) &&
           std::isfinite(entity.state.velocity.y) &&
           std::isfinite(entity.state.velocity.z);
}
inline std::optional<std::vector<std::uint8_t>> encode(const RegionStateSnapshot& snapshot,
                                                       const RegionStateTransferLimits& limits) {
    if (!snapshot.region || !snapshot.source || snapshot.source_epoch == 0 ||
        snapshot.sequence == 0 || snapshot.entities.size() > limits.max_entities ||
        snapshot.entities.size() > std::numeric_limits<std::uint32_t>::max()) return std::nullopt;
    std::unordered_set<std::uint64_t> ids;
    ids.reserve(snapshot.entities.size());
    std::vector<std::uint8_t> out;
    constexpr std::size_t record_bytes = 8 + 2 + 1 + 8 + 8 * 6 + 8 * 4;
    if (snapshot.entities.size() > (limits.max_payload_bytes >= 12 ?
        (limits.max_payload_bytes - 12) / record_bytes : 0)) return std::nullopt;
    out.reserve(16 + snapshot.entities.size() * record_bytes);
    put_u32(out, kMagic);
    put_u8(out, kVersion);
    put_u8(out, 0);
    put_u16(out, 0);
    put_u32(out, static_cast<std::uint32_t>(snapshot.entities.size()));
    for (const auto& entity : snapshot.entities) {
        if (!valid_entity(entity, snapshot.region) || !ids.insert(entity.id.value).second)
            return std::nullopt;
        put_u64(out, entity.id.value);
        put_u16(out, static_cast<std::uint16_t>(entity.type));
        put_u8(out, static_cast<std::uint8_t>(entity.state.lifecycle));
        put_u64(out, entity.state.revision);
        put_double(out, entity.state.position.x);
        put_double(out, entity.state.position.y);
        put_double(out, entity.state.position.z);
        put_double(out, entity.state.velocity.x);
        put_double(out, entity.state.velocity.y);
        put_double(out, entity.state.velocity.z);
        put_u64(out, entity.world.value);
        put_u64(out, entity.region.value);
        put_u64(out, entity.sector.value);
        put_u64(out, entity.cell.value);
        if (out.size() > limits.max_payload_bytes) return std::nullopt;
    }
    return out;
}
inline std::optional<RegionStateSnapshot> decode(std::span<const std::uint8_t> bytes,
                                                 const RegionStateTransferManifest& manifest,
                                                 const RegionStateTransferLimits& limits) {
    if (bytes.size() < 12 || bytes.size() > limits.max_payload_bytes ||
        bytes.size() != manifest.payload_bytes) return std::nullopt;
    std::size_t pos = 0;
    std::uint32_t magic{}, count{};
    std::uint8_t version{}, reserved8{};
    std::uint16_t reserved16{};
    if (!get_u32(bytes, pos, magic) || !get_u8(bytes, pos, version) ||
        !get_u8(bytes, pos, reserved8) || !get_u16(bytes, pos, reserved16) ||
        !get_u32(bytes, pos, count) || magic != kMagic || version != kVersion ||
        reserved8 != 0 || reserved16 != 0 || count != manifest.entity_count ||
        count > limits.max_entities) return std::nullopt;
    constexpr std::size_t record_bytes = 8 + 2 + 1 + 8 + 8 * 6 + 8 * 4;
    if (count > (bytes.size() - pos) / record_bytes ||
        bytes.size() - pos != std::size_t(count) * record_bytes) return std::nullopt;
    RegionStateSnapshot snapshot{manifest.region, manifest.source,
                                 manifest.source_epoch, manifest.sequence, {}};
    snapshot.entities.reserve(count);
    std::unordered_set<std::uint64_t> ids;
    ids.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        Entity entity;
        std::uint16_t type{};
        std::uint8_t lifecycle{};
        if (!get_u64(bytes, pos, entity.id.value) || !get_u16(bytes, pos, type) ||
            !get_u8(bytes, pos, lifecycle) || !get_u64(bytes, pos, entity.state.revision) ||
            !get_double(bytes, pos, entity.state.position.x) ||
            !get_double(bytes, pos, entity.state.position.y) ||
            !get_double(bytes, pos, entity.state.position.z) ||
            !get_double(bytes, pos, entity.state.velocity.x) ||
            !get_double(bytes, pos, entity.state.velocity.y) ||
            !get_double(bytes, pos, entity.state.velocity.z) ||
            !get_u64(bytes, pos, entity.world.value) ||
            !get_u64(bytes, pos, entity.region.value) ||
            !get_u64(bytes, pos, entity.sector.value) ||
            !get_u64(bytes, pos, entity.cell.value)) return std::nullopt;
        entity.type = static_cast<EntityType>(type);
        entity.state.lifecycle = static_cast<EntityLifecycle>(lifecycle);
        if (!valid_entity(entity, manifest.region) || !ids.insert(entity.id.value).second)
            return std::nullopt;
        snapshot.entities.push_back(entity);
    }
    if (pos != bytes.size()) return std::nullopt;
    return snapshot;
}
} // namespace region_transfer_detail

inline std::optional<RegionStateSnapshot> capture_region_state(
    const EntityRegistry& registry, RegionID region, ServerID source,
    std::uint64_t source_epoch, std::uint64_t sequence,
    const RegionStateTransferLimits& limits = {}) {
    if (!region || !source || source_epoch == 0 || sequence == 0) return std::nullopt;
    auto entities = registry.snapshot_region(region);
    if (entities.size() > limits.max_entities) return std::nullopt;
    RegionStateSnapshot snapshot{region, source, source_epoch, sequence, std::move(entities)};
    if (!region_transfer_detail::encode(snapshot, limits)) return std::nullopt;
    return snapshot;
}

struct RegionStateTransferPackage {
    RegionStateTransferManifest manifest;
    std::vector<std::vector<std::uint8_t>> chunks;
};

inline std::optional<RegionStateTransferPackage> make_region_state_transfer(
    const RegionStateSnapshot& snapshot, ServerID target,
    const RegionStateTransferLimits& limits = {}) {
    if (!target || target == snapshot.source || limits.max_chunk_bytes == 0 ||
        limits.max_payload_bytes == 0 || limits.max_chunks == 0 ||
        limits.max_entities == 0) return std::nullopt;
    auto payload = region_transfer_detail::encode(snapshot, limits);
    if (!payload || payload->empty()) return std::nullopt;
    const auto chunk_count = (payload->size() - 1) / limits.max_chunk_bytes + 1;
    if (chunk_count == 0 || chunk_count > limits.max_chunks) return std::nullopt;
    RegionStateTransferPackage package;
    package.manifest = {snapshot.region, snapshot.source, target, snapshot.source_epoch,
                        snapshot.sequence, region_transfer_detail::checksum(*payload),
                        snapshot.entities.size(), payload->size(), chunk_count};
    package.chunks.reserve(chunk_count);
    for (std::size_t offset = 0; offset < payload->size(); offset += limits.max_chunk_bytes) {
        const auto count = std::min(limits.max_chunk_bytes, payload->size() - offset);
        package.chunks.emplace_back(payload->begin() + static_cast<std::ptrdiff_t>(offset),
                                    payload->begin() + static_cast<std::ptrdiff_t>(offset + count));
    }
    return package;
}

// One receiver instance handles one region handoff at a time. The activation callback
// must atomically install the complete snapshot; no partial entity state is exposed here.
class RegionStateTransferReceiver {
public:
    using ActivateFn = std::function<bool(const RegionStateSnapshot&)>;

    RegionStateTransferReceiver(ServerID local_server, ServerID expected_source,
                                std::uint64_t expected_source_epoch,
                                RegionStateTransferLimits limits = {})
        : local_server_(local_server), expected_source_(expected_source),
          expected_source_epoch_(expected_source_epoch), limits_(limits) {
        if (!local_server_ || !expected_source_ || local_server_ == expected_source_ ||
            expected_source_epoch_ == 0 || limits_.max_payload_bytes == 0 ||
            limits_.max_entities == 0 || limits_.max_chunks == 0 ||
            limits_.max_chunk_bytes == 0 || limits_.timeout.count() <= 0)
            throw std::invalid_argument("invalid region transfer receiver configuration");
    }

    bool begin(const RegionStateTransferManifest& manifest,
               std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        if (active_ || !manifest.region || manifest.source != expected_source_ ||
            manifest.target != local_server_ || manifest.source_epoch != expected_source_epoch_ ||
            manifest.sequence == 0 || manifest.sequence <= last_activated_sequence_ ||
            manifest.entity_count > limits_.max_entities ||
            manifest.payload_bytes == 0 || manifest.payload_bytes > limits_.max_payload_bytes ||
            manifest.chunk_count == 0 || manifest.chunk_count > limits_.max_chunks ||
            manifest.chunk_count > manifest.payload_bytes ||
            manifest.chunk_count != (manifest.payload_bytes - 1) / limits_.max_chunk_bytes + 1) return false;
        manifest_ = manifest;
        chunks_.assign(manifest.chunk_count, {});
        received_.assign(manifest.chunk_count, false);
        received_bytes_ = 0;
        deadline_ = now + limits_.timeout;
        active_ = true;
        return true;
    }

    RegionTransferChunkStatus accept_chunk(
        std::size_t index, std::span<const std::uint8_t> bytes,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        if (!active_) return RegionTransferChunkStatus::Rejected;
        if (now >= deadline_) { reset(); return RegionTransferChunkStatus::Expired; }
        if (index >= chunks_.size() || bytes.empty() ||
            bytes.size() > limits_.max_chunk_bytes ||
            (index + 1 < chunks_.size() && bytes.size() != limits_.max_chunk_bytes) ||
            (index + 1 == chunks_.size() &&
             bytes.size() != manifest_.payload_bytes - limits_.max_chunk_bytes * index))
            return RegionTransferChunkStatus::Rejected;
        if (received_[index]) {
            if (chunks_[index].size() == bytes.size() &&
                std::equal(chunks_[index].begin(), chunks_[index].end(), bytes.begin()))
                return RegionTransferChunkStatus::Duplicate;
            reset();
            return RegionTransferChunkStatus::ConflictingDuplicate;
        }
        if (bytes.size() > manifest_.payload_bytes - received_bytes_) {
            reset();
            return RegionTransferChunkStatus::Rejected;
        }
        chunks_[index].assign(bytes.begin(), bytes.end());
        received_[index] = true;
        received_bytes_ += bytes.size();
        if (received_bytes_ != manifest_.payload_bytes ||
            std::find(received_.begin(), received_.end(), false) != received_.end())
            return RegionTransferChunkStatus::Accepted;
        return RegionTransferChunkStatus::Complete;
    }

    bool activate(const ActivateFn& activate_fn,
                  std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        if (!active_ || now >= deadline_ || received_bytes_ != manifest_.payload_bytes ||
            std::find(received_.begin(), received_.end(), false) != received_.end() ||
            !activate_fn) {
            if (active_ && now >= deadline_) reset();
            return false;
        }
        std::vector<std::uint8_t> payload;
        payload.reserve(manifest_.payload_bytes);
        for (const auto& chunk : chunks_) payload.insert(payload.end(), chunk.begin(), chunk.end());
        if (region_transfer_detail::checksum(payload) != manifest_.checksum) {
            reset();
            return false;
        }
        auto snapshot = region_transfer_detail::decode(payload, manifest_, limits_);
        if (!snapshot) { reset(); return false; }
        if (!activate_fn(*snapshot)) return false;
        last_activated_sequence_ = manifest_.sequence;
        reset();
        return true;
    }

    void expire(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        if (active_ && now >= deadline_) reset();
    }

    // Cancel an in-flight transfer when its owning handoff is aborted.
    // This releases buffered chunks immediately instead of blocking a retry until timeout.
    void cancel() noexcept { reset(); }
    bool active() const noexcept { return active_; }
    std::size_t received_bytes() const noexcept { return received_bytes_; }
    std::uint64_t last_activated_sequence() const noexcept { return last_activated_sequence_; }

private:
    void reset() {
        active_ = false;
        manifest_ = {};
        chunks_.clear();
        received_.clear();
        received_bytes_ = 0;
    }

    ServerID local_server_{};
    ServerID expected_source_{};
    std::uint64_t expected_source_epoch_{0};
    RegionStateTransferLimits limits_{};
    RegionStateTransferManifest manifest_{};
    std::vector<std::vector<std::uint8_t>> chunks_;
    std::vector<bool> received_;
    std::size_t received_bytes_{0};
    std::chrono::steady_clock::time_point deadline_{};
    std::uint64_t last_activated_sequence_{0};
    bool active_{false};
};

} // namespace dwe::world
