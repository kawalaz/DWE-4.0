#pragma once

#include "dwe/world/FileRegionHandoffJournalActiveSegmentStore.h"
#include "dwe/world/RegionHandoffJournal.h"

#include <cstdint>
#include <span>
#include <vector>

namespace dwe::world {

// Bridges the journal's record-oriented store contract to one generation-bound
// mutable DWHL segment. The adapter is valid only while its exact coordination
// lock instance is owned by the caller.
class FileRegionHandoffJournalActiveSegmentAdapter final : public IRegionHandoffJournalStore {
public:
    FileRegionHandoffJournalActiveSegmentAdapter(
        const FileRegionHandoffJournalActiveSegmentStore& segment,
        std::uint64_t generation,
        std::uint64_t base_sequence,
        const FileRegionHandoffJournalCoordinationLock& coordination_lock) noexcept
        : segment_(&segment), generation_(generation), base_sequence_(base_sequence),
          coordination_lock_(coordination_lock) {}

    // Switch only after the caller has durably committed the matching manifest.
    bool switch_to(
        const FileRegionHandoffJournalActiveSegmentStore& segment,
        std::uint64_t generation,
        std::uint64_t base_sequence,
        const FileRegionHandoffJournalCoordinationLock& coordination_lock) noexcept {
        if (&coordination_lock != &coordination_lock_ || !coordination_lock_.owns_lock() ||
            generation == 0)
            return false;
        RegionHandoffJournalLogSegment loaded;
        if (segment.load(generation, base_sequence, loaded, coordination_lock_) !=
                FileRegionHandoffJournalLoadResult::Loaded)
            return false;
        segment_ = &segment;
        generation_ = generation;
        base_sequence_ = base_sequence;
        return true;
    }

    RegionHandoffJournalAppendResult append_and_flush(
        std::span<const std::uint8_t> bytes,
        const FileRegionHandoffJournalCoordinationLock* coordination_lock = nullptr) override {
        if (coordination_lock != &coordination_lock_ ||
            !coordination_lock_.owns_lock())
            return RegionHandoffJournalAppendResult::LockNotHeld;

        RegionHandoffJournalRecord record;
        if (!RegionHandoffJournalCodec::decode(bytes, record))
            return RegionHandoffJournalAppendResult::NotWritten;

        switch (segment_->append(generation_, base_sequence_, record,
                                record.sequence, coordination_lock_)) {
        case FileRegionHandoffJournalActiveSegmentResult::Durable:
            return RegionHandoffJournalAppendResult::Durable;
        case FileRegionHandoffJournalActiveSegmentResult::Indeterminate:
            return RegionHandoffJournalAppendResult::Indeterminate;
        case FileRegionHandoffJournalActiveSegmentResult::LockNotHeld:
            return RegionHandoffJournalAppendResult::LockNotHeld;
        case FileRegionHandoffJournalActiveSegmentResult::NotWritten:
        case FileRegionHandoffJournalActiveSegmentResult::AlreadyInitialized:
        case FileRegionHandoffJournalActiveSegmentResult::Conflict:
        case FileRegionHandoffJournalActiveSegmentResult::InvalidRecord:
        case FileRegionHandoffJournalActiveSegmentResult::CapacityExceeded:
            return RegionHandoffJournalAppendResult::NotWritten;
        }
        return RegionHandoffJournalAppendResult::Indeterminate;
    }

    bool read_all(std::vector<std::vector<std::uint8_t>>& out) override {
        if (!coordination_lock_.owns_lock()) return false;
        RegionHandoffJournalLogSegment loaded;
        if (segment_->load(generation_, base_sequence_, loaded, coordination_lock_) !=
            FileRegionHandoffJournalLoadResult::Loaded)
            return false;

        std::vector<std::vector<std::uint8_t>> encoded;
        encoded.reserve(loaded.records.size());
        for (const auto& record : loaded.records) {
            auto bytes = RegionHandoffJournalCodec::encode(record);
            if (!bytes) return false;
            encoded.push_back(std::move(*bytes));
        }
        out = std::move(encoded);
        return true;
    }

private:
    const FileRegionHandoffJournalActiveSegmentStore* segment_;
    std::uint64_t generation_;
    std::uint64_t base_sequence_;
    const FileRegionHandoffJournalCoordinationLock& coordination_lock_;
};

} // namespace dwe::world
