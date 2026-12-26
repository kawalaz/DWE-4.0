#pragma once

#include "dwe/world/RegionMigrationCoordinator.h"
#include "dwe/world/FileRegionHandoffJournalCoordinationLock.h"
#include "dwe/world/RegionHandoffJournal.h"
#include "dwe/world/RegionStateTransfer.h"

#include <cstdint>
#include <functional>
#include <limits>

namespace dwe::world {

// Host-driven, serialized handoff orchestration. Snapshot and final-delta callbacks
// must write only to an isolated target staging area until activate_target succeeds.
// This coordinates in-process primitives; it is not a distributed transaction.
enum class RegionHandoffPhase : std::uint8_t {
    Idle, Preparing, SnapshotStaged, SourceFrozen, FinalDeltaStaged,
    AuthorityCommitted, Activated, AbortPendingRelease, Aborted
};

class RegionHandoffCoordinator {
public:
    using SnapshotStageFn = std::function<bool(const RegionStateSnapshot&)>;
    using DeltaApplyFn = std::function<bool(const ReplicationBatch&)>;
    using SourceFn = std::function<bool()>;
    using TargetActivateFn = std::function<bool()>;
    using AuthorityCommittedFn = std::function<bool(RegionID, ServerID, std::uint64_t)>;

    RegionHandoffCoordinator(RegionMigrationCoordinator& migration,
                             RegionStateTransferReceiver& receiver)
        : migration_(migration), receiver_(receiver) {}

    // Opt-in durable journal mode. The legacy constructor remains non-durable.
    RegionHandoffCoordinator(RegionMigrationCoordinator& migration,
                             RegionStateTransferReceiver& receiver,
                             RegionHandoffJournal& journal,
                             IRegionHandoffJournalStore& store,
                             std::uint64_t transfer_id,
                             FileRegionHandoffJournalCoordinationLock* coordination_lock = nullptr)
        : migration_(migration), receiver_(receiver), journal_(&journal),
          journal_store_(&store), coordination_lock_(coordination_lock),
          transfer_id_(transfer_id) {}

    // Durable snapshot mode: persist the verified payload before host staging.
    // The snapshot store and journal share the same stable transfer ID.
    RegionHandoffCoordinator(RegionMigrationCoordinator& migration,
                             RegionStateTransferReceiver& receiver,
                             RegionHandoffJournal& journal,
                             IRegionHandoffJournalStore& journal_store,
                             IRegionStateSnapshotStore& snapshot_store,
                             std::uint64_t transfer_id,
                             FileRegionHandoffJournalCoordinationLock* coordination_lock = nullptr)
        : migration_(migration), receiver_(receiver), journal_(&journal),
          journal_store_(&journal_store), snapshot_store_(&snapshot_store),
          coordination_lock_(coordination_lock), transfer_id_(transfer_id) {}

    bool begin(RegionID region, ServerID source, ServerID target,
               std::uint64_t source_epoch) {
        if (phase_ != RegionHandoffPhase::Idle || journal_failed_ || !region || !source || !target ||
            source == target || source_epoch == 0 ||
            source_epoch == std::numeric_limits<std::uint64_t>::max())
            return false;
        region_ = region;
        source_ = source;
        target_ = target;
        source_epoch_ = source_epoch;
        if (journal_ && !append_journal(RegionHandoffJournalEvent::Begun)) {
            journal_failed_ = true;
            return false;
        }
        if (!migration_.begin_migration(region, source, target, source_epoch)) {
            // The migration preflight did not start. Close the durable Begun record;
            // if that close cannot be confirmed, this coordinator must not be reused.
            if (journal_ && !append_journal(RegionHandoffJournalEvent::Aborted))
                journal_failed_ = true;
            return false;
        }
        phase_ = RegionHandoffPhase::Preparing;
        return true;
    }

    bool begin_snapshot(const RegionStateTransferManifest& manifest,
                        std::chrono::steady_clock::time_point now =
                            std::chrono::steady_clock::now()) {
        if (phase_ != RegionHandoffPhase::Preparing ||
            manifest.region != region_ || manifest.source != source_ ||
            manifest.target != target_ || manifest.source_epoch != source_epoch_ ||
            manifest.sequence == 0 || !receiver_.begin(manifest, now))
            return false;
        snapshot_sequence_ = manifest.sequence;
        last_delta_sequence_ = manifest.sequence;
        return true;
    }

    RegionTransferChunkStatus accept_snapshot_chunk(
        std::size_t index, std::span<const std::uint8_t> bytes,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        if (phase_ != RegionHandoffPhase::Preparing || snapshot_sequence_ == 0)
            return RegionTransferChunkStatus::Rejected;
        return receiver_.accept_chunk(index, bytes, now);
    }

    bool stage_snapshot(const SnapshotStageFn& stage,
                        std::chrono::steady_clock::time_point now =
                            std::chrono::steady_clock::now()) {
        if (journal_failed_ || phase_ != RegionHandoffPhase::Preparing || snapshot_sequence_ == 0 || !stage)
            return false;
        if (snapshot_store_ &&
            !receiver_.persist_completed_snapshot(transfer_id_, *snapshot_store_)) {
            if (receiver_.storage_indeterminate()) {
                // The snapshot may have reached durable storage even though the
                // store could not confirm the outcome. Preserve that ambiguity in
                // the journal so startup recovery cannot mistake it for a clean
                // pre-snapshot handoff.
                if (journal_)
                    (void)append_journal(RegionHandoffJournalEvent::ReconciliationRequired);
                journal_failed_ = true;
            }
            return false;
        }
        bool staged = false;
        try {
            staged = receiver_.activate([&](const RegionStateSnapshot& snapshot) {
                return snapshot.region == region_ && snapshot.source == source_ &&
                       snapshot.source_epoch == source_epoch_ &&
                       snapshot.sequence == snapshot_sequence_ && stage(snapshot);
            }, now);
        } catch (...) {
            // The host staging callback may have partially mutated isolated target
            // state before throwing. Treat that outcome as ambiguous and quarantine
            // this handoff rather than allowing a second staging attempt.
            if (journal_)
                (void)append_journal(RegionHandoffJournalEvent::ReconciliationRequired);
            journal_failed_ = true;
            return false;
        }
        if (!staged) return false;
        if (journal_ && !append_journal(RegionHandoffJournalEvent::SnapshotStaged)) {
            journal_failed_ = true;
            return false;
        }
        phase_ = RegionHandoffPhase::SnapshotStaged;
        return true;
    }

    // A false callback result must guarantee that no source mutation occurred.
    // If that cannot be guaranteed, throw so the transfer is quarantined for reconciliation.
    bool freeze_source(const SourceFn& freeze) {
        if (journal_failed_ || phase_ != RegionHandoffPhase::SnapshotStaged || !freeze)
            return false;
        if (journal_ && !source_freeze_intent_recorded_) {
            if (!append_journal(RegionHandoffJournalEvent::SourceFreezeIntent)) {
                journal_failed_ = true;
                return false;
            }
            source_freeze_intent_recorded_ = true;
        }
        bool frozen = false;
        try { frozen = freeze(); }
        catch (...) {
            if (journal_) (void)append_journal(RegionHandoffJournalEvent::ReconciliationRequired);
            journal_failed_ = true;
            return false;
        }
        if (!frozen) return false;
        if (journal_ && !append_journal(RegionHandoffJournalEvent::SourceFrozen)) {
            journal_failed_ = true;
            return false;
        }
        phase_ = RegionHandoffPhase::SourceFrozen;
        return true;
    }

    // Delta sequence numbers must be contiguous after the transferred snapshot.
    // Deltas are accepted only before the final stream is sealed. A false callback
    // result must guarantee no staging mutation; a throw is ambiguous and requires
    // reconciliation because the callback may have partially applied the delta.
    bool apply_final_delta(const ReplicationBatch& delta, const DeltaApplyFn& apply) {
        if (journal_failed_ || phase_ != RegionHandoffPhase::SourceFrozen ||
            !apply || delta.kind != ReplicationKind::Delta ||
            last_delta_sequence_ == std::numeric_limits<std::uint64_t>::max() ||
            delta.sequence != last_delta_sequence_ + 1)
            return false;

        bool applied = false;
        try {
            applied = apply(delta);
        } catch (...) {
            if (journal_)
                (void)append_journal(RegionHandoffJournalEvent::ReconciliationRequired);
            journal_failed_ = true;
            return false;
        }
        if (!applied) return false;
        last_delta_sequence_ = delta.sequence;
        return true;
    }

    // Seals the final catch-up stream. An empty catch-up is valid when the source
    // remained unchanged after the snapshot (final_sequence == snapshot_sequence).
    bool seal_final_delta(std::uint64_t final_sequence) {
        if (journal_failed_ || (phase_ != RegionHandoffPhase::SourceFrozen &&
             phase_ != RegionHandoffPhase::FinalDeltaStaged) ||
            final_sequence != last_delta_sequence_)
            return false;
        if (journal_ && !append_journal(RegionHandoffJournalEvent::FinalDeltaSealed, final_sequence)) {
            journal_failed_ = true;
            return false;
        }
        final_delta_sequence_ = final_sequence;
        phase_ = RegionHandoffPhase::FinalDeltaStaged;
        return true;
    }

    // Once authority is fenced, rollback to the old owner is deliberately forbidden.
    // The optional callback is the host's serialized hook for rebinding every interested
    // client's region replication coordinator to the committed epoch. A false result must
    // guarantee no client scope mutation; a throw is ambiguous and requires reconciliation.
    bool commit_authority(const AuthorityCommittedFn& notify_clients = {}) {
        if (journal_failed_) return false;
        if (phase_ == RegionHandoffPhase::FinalDeltaStaged) {
            if (journal_ && !append_journal(RegionHandoffJournalEvent::AuthorityCommitIntent, final_delta_sequence_)) {
                journal_failed_ = true;
                return false;
            }
            if (!migration_.commit_migration(region_, source_, target_, source_epoch_)) {
                // The legacy, non-journal path preserves retry on definite preflight failures
                // (for example, an offline target). Journal mode treats the result as
                // potentially ambiguous because authority may have moved before route publish.
                if (journal_) {
                    (void)append_journal(RegionHandoffJournalEvent::ReconciliationRequired, final_delta_sequence_);
                    journal_failed_ = true;
                }
                return false;
            }
            phase_ = RegionHandoffPhase::AuthorityCommitted;
            if (journal_ && !append_journal(RegionHandoffJournalEvent::AuthorityCommitted, final_delta_sequence_)) {
                journal_failed_ = true;
                return false;
            }
            // Decide once whether this host requires an explicit client-scope rebind.
            // A failed required callback remains pending and cannot be bypassed by
            // retrying commit_authority() without supplying the callback.
            authority_commit_notification_required_ = static_cast<bool>(notify_clients);
            authority_commit_notified_ = !authority_commit_notification_required_;
        } else if (phase_ != RegionHandoffPhase::AuthorityCommitted &&
                   phase_ != RegionHandoffPhase::Activated) {
            return false;
        }

        if (authority_commit_notification_required_ && !authority_commit_notified_) {
            if (!notify_clients) return false;
            bool notified = false;
            try {
                notified = notify_clients(region_, target_, source_epoch_ + 1);
            } catch (...) {
                if (journal_)
                    (void)append_journal(RegionHandoffJournalEvent::ReconciliationRequired,
                                         final_delta_sequence_);
                journal_failed_ = true;
                return false;
            }
            if (!notified) return false;
            authority_commit_notified_ = true;
        }
        return true;
    }

    // ActivationIntent is flushed before publishing the staged state. A false callback
    // must guarantee that no live target state was published; otherwise throw so the
    // coordinator records ReconciliationRequired and blocks automatic retries.
    bool activate_target(const TargetActivateFn& activate) {
        if (journal_failed_) return false;
        if (phase_ == RegionHandoffPhase::Activated) return true;
        if (phase_ != RegionHandoffPhase::AuthorityCommitted ||
            !authority_commit_notified_ || !activate)
            return false;
        if (journal_ && !activation_intent_recorded_) {
            if (!append_journal(RegionHandoffJournalEvent::ActivationIntent, final_delta_sequence_)) {
                journal_failed_ = true;
                return false;
            }
            activation_intent_recorded_ = true;
        }
        bool activated = false;
        try { activated = activate(); }
        catch (...) {
            if (journal_) (void)append_journal(RegionHandoffJournalEvent::ReconciliationRequired, final_delta_sequence_);
            journal_failed_ = true;
            return false;
        }
        if (!activated) return false;
        if (journal_ && !append_journal(RegionHandoffJournalEvent::Activated, final_delta_sequence_)) {
            journal_failed_ = true;
            return false;
        }
        phase_ = RegionHandoffPhase::Activated;
        return true;
    }

    // Valid only before authority fencing. AbortIntent is durable before directory
    // rollback or source release. A false unfreeze result must be a no-op (or safely
    // idempotent); exceptions are ambiguous and require host reconciliation.
    bool abort(const SourceFn& unfreeze) {
        if (journal_failed_) return false;
        if (phase_ == RegionHandoffPhase::Aborted) return true;
        if (phase_ == RegionHandoffPhase::AuthorityCommitted ||
            phase_ == RegionHandoffPhase::Activated ||
            phase_ == RegionHandoffPhase::Idle || !unfreeze)
            return false;
        if (phase_ != RegionHandoffPhase::AbortPendingRelease) {
            if (journal_ && !abort_intent_recorded_) {
                if (!append_journal(RegionHandoffJournalEvent::AbortIntent, final_delta_sequence_)) {
                    journal_failed_ = true;
                    return false;
                }
                abort_intent_recorded_ = true;
            }
            if (!migration_.abort_migration(region_, source_, source_epoch_)) {
                if (journal_) {
                    (void)append_journal(RegionHandoffJournalEvent::ReconciliationRequired, final_delta_sequence_);
                    journal_failed_ = true;
                }
                return false;
            }
            receiver_.cancel();
            phase_ = RegionHandoffPhase::AbortPendingRelease;
        }
        bool released = false;
        try { released = unfreeze(); }
        catch (...) {
            if (journal_) (void)append_journal(RegionHandoffJournalEvent::ReconciliationRequired, final_delta_sequence_);
            journal_failed_ = true;
            return false;
        }
        if (!released) return false;
        if (journal_ && !append_journal(RegionHandoffJournalEvent::Aborted, final_delta_sequence_)) {
            journal_failed_ = true;
            return false;
        }
        phase_ = RegionHandoffPhase::Aborted;
        return true;
    }

    RegionHandoffPhase phase() const noexcept { return phase_; }
    std::uint64_t snapshot_sequence() const noexcept { return snapshot_sequence_; }
    std::uint64_t last_delta_sequence() const noexcept { return last_delta_sequence_; }
    RegionID region() const noexcept { return region_; }
    ServerID source() const noexcept { return source_; }
    ServerID target() const noexcept { return target_; }
    std::uint64_t source_epoch() const noexcept { return source_epoch_; }

private:
    bool append_journal(RegionHandoffJournalEvent event, std::uint64_t final_sequence = 0) {
        if (!journal_ || !journal_store_ || transfer_id_ == 0) return false;
        RegionHandoffJournalRecord record;
        record.transfer_id = transfer_id_;
        record.region = region_;
        record.source = source_;
        record.target = target_;
        record.source_epoch = source_epoch_;
        record.event = event;
        record.snapshot_sequence = snapshot_sequence_;
        record.final_delta_sequence = final_sequence;
        bool acquired_here = false;
        if (coordination_lock_ && !coordination_lock_->owns_lock()) {
            const auto lock_result = coordination_lock_->lock();
            if (lock_result != FileRegionHandoffJournalLockResult::Acquired &&
                lock_result != FileRegionHandoffJournalLockResult::AlreadyOwned)
                return false;
            acquired_here = lock_result == FileRegionHandoffJournalLockResult::Acquired;
        }
        struct UnlockIfAcquired {
            FileRegionHandoffJournalCoordinationLock* lock;
            bool acquired;
            ~UnlockIfAcquired() { if (acquired) lock->unlock(); }
        } release{coordination_lock_, acquired_here};
        return journal_->append(*journal_store_, record, coordination_lock_);
    }

    RegionMigrationCoordinator& migration_;
    RegionStateTransferReceiver& receiver_;
    RegionHandoffPhase phase_{RegionHandoffPhase::Idle};
    RegionID region_{};
    ServerID source_{};
    ServerID target_{};
    std::uint64_t source_epoch_{0};
    std::uint64_t snapshot_sequence_{0};
    std::uint64_t last_delta_sequence_{0};
    std::uint64_t final_delta_sequence_{0};
    bool authority_commit_notified_{false};
    bool authority_commit_notification_required_{false};
    RegionHandoffJournal* journal_{nullptr};
    IRegionHandoffJournalStore* journal_store_{nullptr};
    FileRegionHandoffJournalCoordinationLock* coordination_lock_{nullptr};
    IRegionStateSnapshotStore* snapshot_store_{nullptr};
    std::uint64_t transfer_id_{0};
    bool source_freeze_intent_recorded_{false};
    bool abort_intent_recorded_{false};
    bool activation_intent_recorded_{false};
    bool journal_failed_{false};
};

} // namespace dwe::world
