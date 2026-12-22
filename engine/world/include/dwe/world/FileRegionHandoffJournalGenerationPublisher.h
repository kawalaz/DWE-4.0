#pragma once

#include "dwe/world/FileRegionHandoffJournalCheckpointStore.h"
#include "dwe/world/FileRegionHandoffJournalLogSegmentStore.h"
#include "dwe/world/FileRegionHandoffJournalManifestStore.h"
#include "dwe/world/RegionHandoffJournalManifest.h"

#include <cstdint>

namespace dwe::world {

enum class RegionHandoffJournalGenerationPublishResult : std::uint8_t {
    Durable, AlreadyCurrent, InvalidGeneration, LockNotHeld,
    CheckpointFailed, LogSegmentFailed, ManifestFailed, Indeterminate
};

// The manifest is the commit point: immutable data files are made durable
// before the active manifest can reference them. Callers must capture the
// checkpoint and suffix from one quiesced journal state while holding lock.
class FileRegionHandoffJournalGenerationPublisher final {
public:
    template <typename CheckpointStore, typename LogSegmentStore, typename ManifestStore>
    static RegionHandoffJournalGenerationPublishResult publish(
        const RegionHandoffJournalCheckpoint& checkpoint,
        const RegionHandoffJournalLogSegment& segment,
        std::uint64_t manifest_generation,
        const CheckpointStore& checkpoints,
        const LogSegmentStore& segments,
        const ManifestStore& manifests,
        const FileRegionHandoffJournalCoordinationLock& coordination_lock) {
        if (!coordination_lock.owns_lock())
            return RegionHandoffJournalGenerationPublishResult::LockNotHeld;
        if (!manifest_generation || !checkpoint.generation || !segment.generation ||
            checkpoint.last_global_sequence != segment.base_sequence)
            return RegionHandoffJournalGenerationPublishResult::InvalidGeneration;

        const auto checkpoint_bytes = RegionHandoffJournalCheckpointCodec::encode(checkpoint);
        const auto segment_bytes = RegionHandoffJournalLogSegmentCodec::encode(segment);
        if (!checkpoint_bytes || !segment_bytes)
            return RegionHandoffJournalGenerationPublishResult::InvalidGeneration;

        // Structural codec validation is not enough: a contiguous suffix can
        // still violate transfer identity or state-machine progression relative
        // to the checkpoint. Never commit a manifest that recovery cannot load.
        class SuffixValidationStore final : public IRegionHandoffJournalStore {
        public:
            std::vector<std::vector<std::uint8_t>> records;
            RegionHandoffJournalAppendResult append_and_flush(
                std::span<const std::uint8_t>,
                const FileRegionHandoffJournalCoordinationLock* = nullptr) override {
                return RegionHandoffJournalAppendResult::NotWritten;
            }
            bool read_all(std::vector<std::vector<std::uint8_t>>& out) override {
                out = records;
                return true;
            }
        } suffix_store;
        suffix_store.records.reserve(segment.records.size());
        for (const auto& record : segment.records) {
            const auto encoded = RegionHandoffJournalCodec::encode(record);
            if (!encoded)
                return RegionHandoffJournalGenerationPublishResult::InvalidGeneration;
            suffix_store.records.push_back(*encoded);
        }
        RegionHandoffJournal validation_journal;
        if (!validation_journal.recover_from_checkpoint(checkpoint, suffix_store))
            return RegionHandoffJournalGenerationPublishResult::InvalidGeneration;

        const auto checkpoint_result = checkpoints.publish(checkpoint, coordination_lock);
        if (checkpoint_result == RegionHandoffJournalCheckpointStoreResult::Indeterminate)
            return RegionHandoffJournalGenerationPublishResult::Indeterminate;
        if (checkpoint_result != RegionHandoffJournalCheckpointStoreResult::Durable &&
            checkpoint_result != RegionHandoffJournalCheckpointStoreResult::AlreadyExists)
            return RegionHandoffJournalGenerationPublishResult::CheckpointFailed;

        const auto segment_result = segments.publish(segment, coordination_lock);
        if (segment_result == RegionHandoffJournalLogSegmentStoreResult::Indeterminate)
            return RegionHandoffJournalGenerationPublishResult::Indeterminate;
        if (segment_result != RegionHandoffJournalLogSegmentStoreResult::Durable &&
            segment_result != RegionHandoffJournalLogSegmentStoreResult::AlreadyExists)
            return RegionHandoffJournalGenerationPublishResult::LogSegmentFailed;

        const RegionHandoffJournalManifest manifest{
            manifest_generation,
            checkpoint.generation,
            segment.generation,
            checkpoint.last_global_sequence,
            region_handoff_journal_detail::checksum(*checkpoint_bytes),
            RegionHandoffJournalLogSegmentCodec::digest(*segment_bytes)};
        const auto manifest_result = manifests.publish(manifest, coordination_lock);
        if (manifest_result == RegionHandoffJournalManifestStoreResult::AlreadyCurrent)
            return RegionHandoffJournalGenerationPublishResult::AlreadyCurrent;
        if (manifest_result == RegionHandoffJournalManifestStoreResult::Indeterminate)
            return RegionHandoffJournalGenerationPublishResult::Indeterminate;
        if (manifest_result != RegionHandoffJournalManifestStoreResult::Durable)
            return RegionHandoffJournalGenerationPublishResult::ManifestFailed;
        return RegionHandoffJournalGenerationPublishResult::Durable;
    }
};

} // namespace dwe::world
