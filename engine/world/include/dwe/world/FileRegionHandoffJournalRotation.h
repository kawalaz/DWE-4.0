#pragma once

#include "dwe/world/FileRegionHandoffJournalActiveSegmentAdapter.h"
#include "dwe/world/FileRegionHandoffJournalGenerationPublisher.h"
#include "dwe/world/FileRegionHandoffJournalGenerationRecovery.h"

namespace dwe::world {

enum class FileRegionHandoffJournalRotationResult : std::uint8_t {
    Durable, AlreadyCurrent, InvalidRequest, LockNotHeld,
    ActiveSegmentFailed, PublishFailed, Indeterminate, CommittedSwitchFailed
};

// Coordinates the durable handoff from the current mutable segment to a new
// generation. The manifest is committed before the live adapter is rebound.
// The caller must quiesce local journal users and hold the shared lock for the
// complete operation; all other processes are excluded by that same lock.
class FileRegionHandoffJournalRotation final {
public:
    template <typename CheckpointStore, typename LogSegmentStore, typename ManifestStore>
    static FileRegionHandoffJournalRotationResult rotate(
        RegionHandoffJournal& journal,
        FileRegionHandoffJournalActiveSegmentAdapter& active_writer,
        const FileRegionHandoffJournalActiveSegmentStore& next_active_segment,
        std::uint64_t next_generation,
        const CheckpointStore& checkpoints,
        const LogSegmentStore& sealed_segments,
        const ManifestStore& manifests,
        const FileRegionHandoffJournalCoordinationLock& coordination_lock) {
        // Hold the process-local transaction gate from checkpoint capture
        // through manifest commit and live-writer rebinding. Appends using
        // this lock object wait until the new generation is fully active.
        auto local_transaction = coordination_lock.acquire_local_transaction();
        if (!coordination_lock.owns_lock())
            return FileRegionHandoffJournalRotationResult::LockNotHeld;
        if (!next_generation)
            return FileRegionHandoffJournalRotationResult::InvalidRequest;

        // A previous attempt may have committed the manifest but lost its
        // acknowledgement, or failed while rebinding the live writer. Reconcile
        // only through the manifest-authenticated active generation; never
        // replay the stale pre-rotation adapter as a legacy journal.
        if (journal.generation_recovery_required()) {
            const auto recovered = FileRegionHandoffJournalGenerationRecovery::recover_active(
                journal, manifests, checkpoints, sealed_segments, next_active_segment,
                coordination_lock);
            if (recovered != RegionHandoffJournalGenerationRecoveryResult::RecoveredActive)
                return recovered == RegionHandoffJournalGenerationRecoveryResult::LockNotHeld
                    ? FileRegionHandoffJournalRotationResult::LockNotHeld
                    : FileRegionHandoffJournalRotationResult::Indeterminate;
            const auto base_sequence = journal.checkpoint_base_sequence();
            if (!base_sequence ||
                !active_writer.switch_to(next_active_segment, next_generation,
                                         *base_sequence, coordination_lock)) {
                journal.require_recovery();
                return FileRegionHandoffJournalRotationResult::CommittedSwitchFailed;
            }
            return FileRegionHandoffJournalRotationResult::AlreadyCurrent;
        }

        auto checkpoint = journal.create_checkpoint(next_generation, active_writer,
                                                     coordination_lock);
        if (!checkpoint)
            return FileRegionHandoffJournalRotationResult::InvalidRequest;

        const auto base_sequence = checkpoint->last_global_sequence;
        const auto initialized = next_active_segment.initialize(
            next_generation, base_sequence, coordination_lock);
        if (initialized == FileRegionHandoffJournalActiveSegmentResult::Indeterminate)
            return FileRegionHandoffJournalRotationResult::Indeterminate;
        if (initialized != FileRegionHandoffJournalActiveSegmentResult::Durable &&
            initialized != FileRegionHandoffJournalActiveSegmentResult::AlreadyInitialized)
            return FileRegionHandoffJournalRotationResult::ActiveSegmentFailed;

        // Validate even an idempotently pre-existing file before publication.
        RegionHandoffJournalLogSegment active_image;
        if (next_active_segment.load(next_generation, base_sequence, active_image,
                                     coordination_lock) !=
                FileRegionHandoffJournalLoadResult::Loaded ||
            !active_image.records.empty())
            return FileRegionHandoffJournalRotationResult::ActiveSegmentFailed;

        const RegionHandoffJournalLogSegment empty_boundary{
            next_generation, base_sequence, {}};
        const auto published = FileRegionHandoffJournalGenerationPublisher::publish(
            *checkpoint, empty_boundary, next_generation, checkpoints, sealed_segments,
            manifests, coordination_lock);

        if (published == RegionHandoffJournalGenerationPublishResult::Indeterminate) {
            journal.require_recovery();
            return FileRegionHandoffJournalRotationResult::Indeterminate;
        }
        if (published == RegionHandoffJournalGenerationPublishResult::ManifestFailed ||
            published == RegionHandoffJournalGenerationPublishResult::CheckpointFailed ||
            published == RegionHandoffJournalGenerationPublishResult::LogSegmentFailed)
            return FileRegionHandoffJournalRotationResult::PublishFailed;
        if (published != RegionHandoffJournalGenerationPublishResult::Durable &&
            published != RegionHandoffJournalGenerationPublishResult::AlreadyCurrent)
            return FileRegionHandoffJournalRotationResult::InvalidRequest;

        // Manifest is now the durable commit point. Only now may live appends
        // move to the new generation-bound file.
        if (!active_writer.switch_to(next_active_segment, next_generation,
                                     base_sequence, coordination_lock)) {
            journal.require_recovery();
            return FileRegionHandoffJournalRotationResult::CommittedSwitchFailed;
        }

        // The journal's next append refreshes its state from the active writer.
        // Re-anchor that refresh at the committed checkpoint; otherwise it
        // would parse the new suffix as a legacy sequence-1 journal and reject
        // the first post-rotation append whenever base_sequence is nonzero.
        if (!journal.recover_from_checkpoint(*checkpoint, active_writer)) {
            journal.require_recovery();
            return FileRegionHandoffJournalRotationResult::CommittedSwitchFailed;
        }

        if (published == RegionHandoffJournalGenerationPublishResult::AlreadyCurrent)
            return FileRegionHandoffJournalRotationResult::AlreadyCurrent;
        return FileRegionHandoffJournalRotationResult::Durable;
    }
};

} // namespace dwe::world
