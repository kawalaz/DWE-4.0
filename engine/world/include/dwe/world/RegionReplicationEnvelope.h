#pragma once

#include "dwe/core/Packet.h"
#include "dwe/world/WorldReplication.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace dwe::world {

// Region replication envelope (DWRE v1). It binds each ordinary DWRP chunk to
// the region lease epoch under which the server published it. The authenticated
// transport protects these bytes in transit; this envelope is not authentication.
inline constexpr std::uint32_t kRegionReplicationEnvelopeMagic = 0x44575245; // "DWRE"
inline constexpr std::uint8_t kRegionReplicationEnvelopeVersion = 1;
inline constexpr std::size_t kRegionReplicationEnvelopeHeaderSize = 26;

struct RegionReplicationEnvelopeView {
    RegionID region{};
    std::uint64_t ownership_epoch{0};
    std::span<const std::uint8_t> payload{};
};

class RegionReplicationEnvelopeCodec {
public:
    static bool encode(RegionID region, std::uint64_t ownership_epoch,
                       std::span<const std::uint8_t> payload,
                       std::vector<std::uint8_t>& output) {
        if (!region || ownership_epoch == 0 || payload.empty() ||
            payload.size() > dwe::core::kMaxChannelDataSize -
                                 kRegionReplicationEnvelopeHeaderSize) {
            return false;
        }

        output.clear();
        output.reserve(kRegionReplicationEnvelopeHeaderSize + payload.size());
        write_u32(output, kRegionReplicationEnvelopeMagic);
        output.push_back(kRegionReplicationEnvelopeVersion);
        output.push_back(0); // flags, reserved
        write_u16(output, 0); // reserved
        write_u64(output, region.value);
        write_u64(output, ownership_epoch);
        write_u16(output, static_cast<std::uint16_t>(payload.size()));
        output.insert(output.end(), payload.begin(), payload.end());
        return output.size() <= dwe::core::kMaxChannelDataSize;
    }

    static bool decode_for_epoch(std::span<const std::uint8_t> wire,
                                  RegionID expected_region,
                                  std::uint64_t expected_epoch,
                                  RegionReplicationEnvelopeView& output) noexcept {
        return expected_region && expected_epoch != 0 &&
               decode(wire, output) && output.region == expected_region &&
               output.ownership_epoch == expected_epoch;
    }

    static bool decode(std::span<const std::uint8_t> wire,
                       RegionReplicationEnvelopeView& output) noexcept {
        if (wire.size() < kRegionReplicationEnvelopeHeaderSize ||
            wire.size() > dwe::core::kMaxChannelDataSize) {
            return false;
        }

        std::size_t offset = 0;
        std::uint32_t magic = 0;
        std::uint16_t reserved = 0;
        std::uint16_t payload_size = 0;
        std::uint64_t region = 0;
        std::uint64_t epoch = 0;
        if (!read_u32(wire, offset, magic) ||
            magic != kRegionReplicationEnvelopeMagic ||
            wire[offset++] != kRegionReplicationEnvelopeVersion ||
            wire[offset++] != 0 ||
            !read_u16(wire, offset, reserved) || reserved != 0 ||
            !read_u64(wire, offset, region) || region == 0 ||
            !read_u64(wire, offset, epoch) || epoch == 0 ||
            !read_u16(wire, offset, payload_size) || payload_size == 0 ||
            payload_size != wire.size() - offset) {
            return false;
        }

        output.region = RegionID{region};
        output.ownership_epoch = epoch;
        output.payload = wire.subspan(offset, payload_size);
        return true;
    }

private:
    static void write_u16(std::vector<std::uint8_t>& out, std::uint16_t value) {
        out.push_back(static_cast<std::uint8_t>(value >> 8));
        out.push_back(static_cast<std::uint8_t>(value));
    }

    static void write_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
        for (int shift = 24; shift >= 0; shift -= 8)
            out.push_back(static_cast<std::uint8_t>(value >> shift));
    }

    static void write_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
        for (int shift = 56; shift >= 0; shift -= 8)
            out.push_back(static_cast<std::uint8_t>(value >> shift));
    }

    static bool read_u16(std::span<const std::uint8_t> wire, std::size_t& offset,
                         std::uint16_t& value) noexcept {
        if (offset + 2 > wire.size()) return false;
        value = (std::uint16_t(wire[offset]) << 8) | wire[offset + 1];
        offset += 2;
        return true;
    }

    static bool read_u32(std::span<const std::uint8_t> wire, std::size_t& offset,
                         std::uint32_t& value) noexcept {
        if (offset + 4 > wire.size()) return false;
        value = 0;
        for (int i = 0; i < 4; ++i) value = (value << 8) | wire[offset++];
        return true;
    }

    static bool read_u64(std::span<const std::uint8_t> wire, std::size_t& offset,
                         std::uint64_t& value) noexcept {
        if (offset + 8 > wire.size()) return false;
        value = 0;
        for (int i = 0; i < 8; ++i) value = (value << 8) | wire[offset++];
        return true;
    }
};

} // namespace dwe::world
