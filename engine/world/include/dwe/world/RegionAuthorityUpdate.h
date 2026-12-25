#pragma once

#include "dwe/world/WorldReplication.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace dwe::world {

// DWLU v1 carries a trusted region lease epoch change on the same reliable-ordered
// WorldSync stream as region snapshots/deltas. Sharing that stream gives the update
// a defined order relative to data from the old and new owners.
inline constexpr std::uint32_t kRegionAuthorityUpdateMagic = 0x44574C55; // "DWLU"
inline constexpr std::uint8_t kRegionAuthorityUpdateVersion = 1;
inline constexpr std::size_t kRegionAuthorityUpdateWireSize = 21;

struct RegionAuthorityUpdate {
    RegionID region{};
    std::uint64_t ownership_epoch{0};
};

class RegionAuthorityUpdateCodec {
public:
    static bool encode(const RegionAuthorityUpdate& update,
                       std::vector<std::uint8_t>& output) {
        if (!update.region || update.ownership_epoch == 0) return false;
        output.clear();
        output.reserve(kRegionAuthorityUpdateWireSize);
        write_u32(output, kRegionAuthorityUpdateMagic);
        output.push_back(kRegionAuthorityUpdateVersion);
        write_u64(output, update.region.value);
        write_u64(output, update.ownership_epoch);
        return true;
    }

    static bool has_magic(std::span<const std::uint8_t> wire) noexcept {
        return wire.size() >= 4 &&
               wire[0] == 0x44 && wire[1] == 0x57 &&
               wire[2] == 0x4C && wire[3] == 0x55;
    }

    static bool decode(std::span<const std::uint8_t> wire,
                       RegionAuthorityUpdate& update) noexcept {
        if (wire.size() != kRegionAuthorityUpdateWireSize) return false;
        std::size_t offset = 0;
        std::uint32_t magic = 0;
        std::uint64_t region = 0, epoch = 0;
        if (!read_u32(wire, offset, magic) || magic != kRegionAuthorityUpdateMagic ||
            wire[offset++] != kRegionAuthorityUpdateVersion ||
            !read_u64(wire, offset, region) || region == 0 ||
            !read_u64(wire, offset, epoch) || epoch == 0) return false;
        update = {RegionID{region}, epoch};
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
