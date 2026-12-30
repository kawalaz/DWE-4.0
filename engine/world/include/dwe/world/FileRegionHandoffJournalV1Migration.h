#pragma once

#include "dwe/world/FileRegionHandoffJournalActiveSegmentAdapter.h"
#include "dwe/world/FileRegionHandoffJournalGenerationPublisher.h"

namespace dwe::world {

enum class FileRegionHandoffJournalV1MigrationResult : std::uint8_t {
    Durable, InvalidRequest, LockNotHeld, ActiveSegmentFailed,
    PublishFailed, Indeterminate, CommittedSwitchFailed
};

// One-way, non-destructive migration from the legacy sequence-1 DWHJ file
// into the checkpoint + immutable boundary + mutable active-segment layout.
// The legacy file is never truncated, renamed, or deleted. The caller must
// quiesce local journal users and hold the journal-wide lock throughout.
class FileRegionHandoffJournalV1Migration final {
public:
    static FileRegionHandoffJournalV1MigrationResult migrate(
        RegionHandoffJournal& journal,
        IRegionHandoffJournalStore& legacy_store,
        FileRegionHandoffJournalActiveSegmentAdapter& active_writer,
        const FileRegionHandoffJournalActiveSegmentStore& next_active_segment,
        std::uint64_t next_generation,
        const FileRegionHandoffJournalCheckpointStore& checkpoints,
        const FileRegionHandoffJournalLogSegmentStore& sealed_segments,
        const FileRegionHandoffJournalManifestStore& manifests,
        const FileRegionHandoffJournalCoordinationLock& coordination_lock) {
        auto local_transaction = coordination_lock.acquire_local_transaction();
        if (!coordination_lock.owns_lock())
            return FileRegionHandoffJournalV1MigrationResult::LockNotHeld;
        if (next_generation == 0 || journal.generation_recovery_required() ||
            journal.checkpoint_base_sequence().has_value())
            return FileRegionHandoffJournalV1MigrationResult::InvalidRequest;

        const auto checkpoint = journal.create_checkpoint(
            next_generation, legacy_store, coordination_lock);
        if (!checkpoint)
            return FileRegionHandoffJournalV1MigrationResult::InvalidRequest;

        const auto base_sequence = checkpoint->last_global_sequence;
        const auto initialized = next_active_segment.initialize(
            next_generation, base_sequence, coordination_lock);
        if (initialized == FileRegionHandoffJournalActiveSegmentResult::Indeterminate)
            return FileRegionHandoffJournalV1MigrationResult::Indeterminate;
        if (initialized != FileRegionHandoffJournalActiveSegmentResult::Durable &&
            initialized != FileRegionHandoffJournalActiveSegmentResult::AlreadyInitialized)
            return FileRegionHandoffJournalV1MigrationResult::ActiveSegmentFailed;

        RegionHandoffJournalLogSegment active_image;
        if (next_active_segment.load(next_generation, base_sequence, active_image,
                                     coordination_lock) !=
                FileRegionHandoffJournalLoadResult::Loaded ||
            !active_image.records.empty())
            return FileRegionHandoffJournalV1MigrationResult::ActiveSegmentFailed;

        const RegionHandoffJournalLogSegment empty_boundary{
            next_generation, base_sequence, {}};
        const auto published = FileRegionHandoffJournalGenerationPublisher::publish(
            *checkpoint, empty_boundary, next_generation, checkpoints, sealed_segments,
            manifests, coordination_lock);

        if (published == RegionHandoffJournalGenerationPublishResult::Indeterminate) {
            std::vector<RegionHandoffJournalManifest> candidates;
            std::size_t active_count = 0;
            const auto loaded = manifests.load_candidates_result(candidates, &active_count);
            if (loaded == FileRegionHandoffJournalLoadResult::IoError ||
                loaded == FileRegionHandoffJournalLoadResult::InvalidData ||
                (loaded == FileRegionHandoffJournalLoadResult::Loaded && active_count == 0) ||
                (!candidates.empty() && candidates.front().generation == next_generation))
                journal.require_recovery();
            return FileRegionHandoffJournalV1MigrationResult::Indeterminate;
        }
        if (published != FileRegionHandoffJournalGenerationPublishResult::Durable &&
            published != FileRegionHandoffJournalGenerationPublishResult::AlreadyCurrent)
            return FileRegionHandoffJournalV1MigrationResult::PublishFailed;

        if (!active_writer.switch_to(next_active_segment, next_generation,
                                     base_sequence, coordination_lock)) {
            journal.require_recovery();
            return FileRegionHandoffJournalV1MigrationResult::CommittedSwitchFailed;
        }
        if (!journal.recover_from_checkpoint(*checkpoint, active_writer)) {
            journal.require_recovery();
            return FileRegionHandoffJournalV1MigrationResult::CommittedSwitchFailed;
        }
        return FileRegionHandoffJournalV1MigrationResult::Durable;
    }
};

} // namespace dwe::world
