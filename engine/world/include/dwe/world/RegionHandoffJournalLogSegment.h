#pragma once

#include "dwe/world/RegionHandoffJournal.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace dwe::world {

// Immutable DWHL v1 segment image. The manifest digest is the FNV-1a checksum
// of the complete encoded image; it is corruption detection, not authentication.
struct RegionHandoffJournalLogSegment {
    std::uint64_t generation{0};
    std::uint64_t base_sequence{0};
    std::vector<RegionHandoffJournalRecord> records;
};

class RegionHandoffJournalLogSegmentCodec final {
    static constexpr std::uint32_t magic = 0x4457484C; // DWHL
    static constexpr std::uint32_t version = 1;
    static constexpr std::size_t header_bytes = 32;

public:
    // The fixed header is persisted once when an active segment is created.
    // Append writers can then add fixed-size records without re-encoding the
    // existing suffix. The header checksum covers the first 24 bytes.
    static std::optional<std::vector<std::uint8_t>> encode_header(
        std::uint64_t generation, std::uint64_t base_sequence) {
        if (generation == 0 ||
            base_sequence == std::numeric_limits<std::uint64_t>::max())
            return std::nullopt;
        std::vector<std::uint8_t> bytes;
        bytes.reserve(header_bytes);
        region_handoff_journal_detail::put32(bytes, magic);
        region_handoff_journal_detail::put32(bytes, version);
        region_handoff_journal_detail::put64(bytes, generation);
        region_handoff_journal_detail::put64(bytes, base_sequence);
        region_handoff_journal_detail::put64(
            bytes, region_handoff_journal_detail::checksum(bytes));
        return bytes;
    }

    // Decode into temporaries so failed validation never changes caller state.
    static bool decode_header(std::span<const std::uint8_t> bytes,
                              std::uint64_t& generation,
                              std::uint64_t& base_sequence) {
        if (bytes.size() < header_bytes) return false;
        std::size_t position = 0;
        std::uint32_t found_magic{}, found_version{};
        std::uint64_t decoded_generation{}, decoded_base{}, stored_checksum{};
        if (!region_handoff_journal_detail::get32(bytes, position, found_magic) ||
            found_magic != magic ||
            !region_handoff_journal_detail::get32(bytes, position, found_version) ||
            found_version != version ||
            !region_handoff_journal_detail::get64(bytes, position, decoded_generation) ||
            !region_handoff_journal_detail::get64(bytes, position, decoded_base) ||
            !region_handoff_journal_detail::get64(bytes, position, stored_checksum) ||
            stored_checksum != region_handoff_journal_detail::checksum(bytes.first(24)) ||
            decoded_generation == 0 ||
            decoded_base == std::numeric_limits<std::uint64_t>::max())
            return false;
        generation = decoded_generation;
        base_sequence = decoded_base;
        return true;
    }

    // Encode exactly the next record for an active segment append. The
    // caller supplies the sequence derived from the durable segment tail.
    static std::optional<std::vector<std::uint8_t>> encode_next_record(
        const RegionHandoffJournalRecord& record,
        std::uint64_t expected_sequence) {
        if (expected_sequence == 0 ||
            expected_sequence == std::numeric_limits<std::uint64_t>::max() ||
            record.sequence != expected_sequence ||
            !region_handoff_journal_detail::valid(record))
            return std::nullopt;
        return RegionHandoffJournalCodec::encode(record);
    }

    static bool validate(const RegionHandoffJournalLogSegment& segment) noexcept {
        if (segment.generation == 0 ||
            segment.base_sequence == std::numeric_limits<std::uint64_t>::max())
            return false;
        std::uint64_t expected = segment.base_sequence + 1;
        for (const auto& record : segment.records) {
            if (!region_handoff_journal_detail::valid(record) ||
                record.sequence != expected ||
                expected == std::numeric_limits<std::uint64_t>::max())
                return false;
            ++expected;
        }
        return true;
    }

    static std::optional<std::vector<std::uint8_t>> encode(
        const RegionHandoffJournalLogSegment& segment) {
        if (!validate(segment)) return std::nullopt;
        constexpr auto record_bytes = region_handoff_journal_detail::encoded_bytes;
        const auto maximum = std::vector<std::uint8_t>{}.max_size();
        if (segment.records.size() > (maximum - header_bytes) / record_bytes)
            return std::nullopt;

        auto header = encode_header(segment.generation, segment.base_sequence);
        if (!header) return std::nullopt;
        std::vector<std::uint8_t> bytes = std::move(*header);
        bytes.reserve(header_bytes + segment.records.size() * record_bytes);
        for (const auto& record : segment.records) {
            auto encoded = RegionHandoffJournalCodec::encode(record);
            if (!encoded) return std::nullopt;
            bytes.insert(bytes.end(), encoded->begin(), encoded->end());
        }
        return bytes;
    }

    static bool decode(std::span<const std::uint8_t> bytes,
                       RegionHandoffJournalLogSegment& out) {
        constexpr auto record_bytes = region_handoff_journal_detail::encoded_bytes;
        if (bytes.size() < header_bytes ||
            (bytes.size() - header_bytes) % record_bytes != 0)
            return false;

        RegionHandoffJournalLogSegment decoded;
        if (!decode_header(bytes, decoded.generation, decoded.base_sequence))
            return false;
        const std::size_t position = header_bytes;

        const auto count = (bytes.size() - header_bytes) / record_bytes;
        decoded.records.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            RegionHandoffJournalRecord record;
            if (!RegionHandoffJournalCodec::decode(
                    bytes.subspan(header_bytes + i * record_bytes, record_bytes), record))
                return false;
            decoded.records.push_back(record);
        }
        if (!validate(decoded)) return false;
        out = std::move(decoded);
        return true;
    }

    static std::uint64_t digest(std::span<const std::uint8_t> bytes) noexcept {
        return region_handoff_journal_detail::checksum(bytes);
    }

    static constexpr std::size_t header_size() noexcept { return header_bytes; }
};

} // namespace dwe::world
