#include "dwe/world/RegionHandoffCoordinator.h"
#include "dwe/world/RegionHandoffJournal.h"
#include "dwe/world/RegionHandoffRecovery.h"
#include "dwe/world/RegionHandoffStartupAssessment.h"

#include <filesystem>
#include <iostream>

using namespace dwe::world;

class IndeterminateSnapshotStore final : public IRegionStateSnapshotStore {
public:
    RegionStateSnapshotStoreWriteResult write(
        std::uint64_t, const RegionStateTransferManifest&,
        std::span<const std::uint8_t>) override {
        ++write_calls;
        return RegionStateSnapshotStoreWriteResult::Indeterminate;
    }
    bool read(std::uint64_t, StoredRegionStateSnapshot&) const override { return false; }
    int write_calls{0};
};

class MemoryJournalStore final : public IRegionHandoffJournalStore {
public:
    RegionHandoffJournalAppendResult append_and_flush(
        std::span<const std::uint8_t> bytes,
        const FileRegionHandoffJournalCoordinationLock* coordination_lock = nullptr) override {
        if (coordination_lock && coordination_lock->owns_lock())
            append_observed_with_lock = true;
        ++append_calls;
        if (append_calls == fail_on_append_call ||
            result == RegionHandoffJournalAppendResult::NotWritten)
            return RegionHandoffJournalAppendResult::NotWritten;
        records.emplace_back(bytes.begin(), bytes.end());
        return result;
    }
    bool read_all(std::vector<std::vector<std::uint8_t>>& out) override {
        if (!read_ok) return false;
        out = records;
        return true;
    }
    std::vector<std::vector<std::uint8_t>> records;
    RegionHandoffJournalAppendResult result{RegionHandoffJournalAppendResult::Durable};
    std::size_t append_calls{0};
    std::size_t fail_on_append_call{0};
    bool append_observed_with_lock{false};
    bool read_ok{true};
};

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    // The next authority epoch must be representable. Reject the maximum source
    // epoch before persisting Begun or entering migration preflight.
    RegionAuthority overflow_authority;
    WorldRegionDirectory overflow_directory;
    RegionMigrationCoordinator overflow_migration(overflow_authority, overflow_directory);
    check(overflow_directory.register_server({61}), "register epoch-overflow source");
    check(overflow_directory.register_server({62}), "register epoch-overflow target");
    check(overflow_migration.assign_region({67}, {61}), "assign epoch-overflow region");
    RegionStateTransferLimits overflow_limits;
    RegionStateTransferReceiver overflow_receiver({62}, {61},
        std::numeric_limits<std::uint64_t>::max(), overflow_limits);
    MemoryJournalStore overflow_store;
    RegionHandoffJournal overflow_journal;
    RegionHandoffCoordinator overflow_handoff(overflow_migration, overflow_receiver,
        overflow_journal, overflow_store, 67001);
    check(!overflow_handoff.begin({67}, {61}, {62},
        std::numeric_limits<std::uint64_t>::max()), "reject unadvanceable source epoch");
    check(overflow_store.append_calls == 0 && overflow_store.records.empty(),
        "epoch overflow rejection writes no Begun journal record");
    check(overflow_handoff.phase() == RegionHandoffPhase::Idle,
        "epoch overflow rejection leaves coordinator idle");

    RegionAuthority authority;
    WorldRegionDirectory directory;
    RegionMigrationCoordinator migration(authority, directory);
    check(directory.register_server({1}), "register source");
    check(directory.register_server({2}), "register target");
    check(migration.assign_region({7}, {1}), "assign source region");

    RegionStateTransferLimits limits;
    limits.max_chunk_bytes = 128;
    RegionStateSnapshot snapshot{{7}, {1}, 1, 10, {}};
    auto package = make_region_state_transfer(snapshot, {2}, limits);
    check(package.has_value(), "create empty-region snapshot package");
    if (!package) return 1;

    RegionStateTransferReceiver receiver({2}, {1}, 1, limits);
    RegionHandoffCoordinator handoff(migration, receiver);
    check(handoff.begin({7}, {1}, {2}, 1), "begin handoff");
    check(handoff.phase() == RegionHandoffPhase::Preparing, "preparing phase");
    auto wrong = package->manifest;
    wrong.source_epoch = 2;
    check(!handoff.begin_snapshot(wrong), "reject snapshot from stale epoch");
    check(handoff.begin_snapshot(package->manifest), "begin valid snapshot");
    for (std::size_t i = 0; i < package->chunks.size(); ++i)
        handoff.accept_snapshot_chunk(i, package->chunks[i]);
    bool snapshot_staged = false;
    check(handoff.stage_snapshot([&](const RegionStateSnapshot& received) {
        snapshot_staged = received.sequence == 10 && received.entities.empty();
        return snapshot_staged;
    }), "stage complete snapshot");
    check(snapshot_staged && handoff.phase() == RegionHandoffPhase::SnapshotStaged,
          "snapshot remains isolated before activation");

    bool frozen = false;
    check(!handoff.freeze_source([] { return false; }), "freeze failure keeps source phase");
    check(handoff.freeze_source([&] { frozen = true; return true; }), "freeze source");
    check(frozen && handoff.phase() == RegionHandoffPhase::SourceFrozen, "source frozen");

    int applied = 0;
    ReplicationBatch delta11{ReplicationKind::Delta, 11, {}, {}, 0};
    ReplicationBatch delta12{ReplicationKind::Delta, 12, {}, {}, 0};
    ReplicationBatch wrong_kind{ReplicationKind::Snapshot, 11, {}, {}, 0};
    ReplicationBatch gap{ReplicationKind::Delta, 12, {}, {}, 0};
    check(!handoff.apply_final_delta(wrong_kind, [&](const ReplicationBatch&) {
        ++applied; return true;
    }), "reject non-delta final batch");
    check(!handoff.apply_final_delta(gap, [&](const ReplicationBatch&) {
        ++applied; return true;
    }), "reject delta sequence gap");
    check(!handoff.apply_final_delta(delta11, [](const ReplicationBatch&) { return false; }),
          "failed delta apply does not advance sequence");
    check(handoff.apply_final_delta(delta11, [&](const ReplicationBatch& delta) {
        ++applied; return delta.sequence == 11;
    }), "apply first final delta");
    check(handoff.apply_final_delta(delta12, [&](const ReplicationBatch& delta) {
        ++applied; return delta.sequence == 12;
    }), "apply second final delta");
    check(applied == 2 && handoff.last_delta_sequence() == 12, "contiguous delta cursor");
    check(!handoff.seal_final_delta(11), "reject incomplete final delta seal");
    check(handoff.seal_final_delta(12), "seal final delta");
    int post_seal_apply_calls = 0;
    ReplicationBatch delta13{ReplicationKind::Delta, 13, {}, {}, 0};
    check(!handoff.apply_final_delta(delta13, [&](const ReplicationBatch&) {
        ++post_seal_apply_calls;
        return true;
    }) && post_seal_apply_calls == 0 && handoff.last_delta_sequence() == 12,
          "reject deltas after the final stream has been sealed");

    // A target outage blocks the fence without disturbing the old authority.
    check(directory.set_server_availability({2}, ServerAvailability::Offline),
          "target goes offline before commit");
    check(!handoff.commit_authority(), "offline target blocks authority commit");
    auto lease = authority.lease({7});
    check(lease && lease->owner == ServerID{1} && lease->epoch == 1,
          "failed commit keeps source authority");
    check(directory.set_server_availability({2}, ServerAvailability::Online),
          "target returns online");

    // Authority commit and client replication-scope rebinding are separate retryable
    // steps: after the lease is fenced, a failed host callback must not roll authority back.
    int scope_bind_attempts = 0;
    check(!handoff.commit_authority([&](RegionID region, ServerID owner, std::uint64_t epoch) {
        ++scope_bind_attempts;
        return region != RegionID{7} || owner != ServerID{2} || epoch != 2;
    }), "failed client scope binding is reported after authority commit");
    check(handoff.phase() == RegionHandoffPhase::AuthorityCommitted,
          "failed client binding keeps the committed authority phase");
    lease = authority.lease({7});
    check(lease && lease->owner == ServerID{2} && lease->epoch == 2,
          "new owner fenced at next epoch");
    check(!handoff.activate_target([] { return true; }),
          "target activation is blocked until client replication scopes are rebound");
    bool clients_rebound = false;
    check(handoff.commit_authority([&](RegionID region, ServerID owner, std::uint64_t epoch) {
        ++scope_bind_attempts;
        clients_rebound = region == RegionID{7} && owner == ServerID{2} && epoch == 2;
        return clients_rebound;
    }), "retry client scope binding after authority commit");
    check(clients_rebound && scope_bind_attempts == 2,
          "host callback receives committed region, owner and next epoch exactly until success");
    check(handoff.commit_authority([](RegionID, ServerID, std::uint64_t) {
        return false;
    }), "successful client scope binding is not repeated");
    check(!handoff.abort([] { return true; }), "cannot roll back after authority fence");
    check(!handoff.activate_target([] { return false; }), "failed activation remains retryable");
    check(handoff.phase() == RegionHandoffPhase::AuthorityCommitted,
          "failed activation keeps committed phase");
    check(handoff.activate_target([] { return true; }), "retry target activation");
    check(handoff.activate_target([] { return false; }), "activation is idempotent after success");
    check(handoff.phase() == RegionHandoffPhase::Activated, "activated phase");

    // A second migration verifies abort before fencing.
    RegionStateTransferReceiver receiver2({1}, {2}, 2, limits);
    RegionHandoffCoordinator aborted(migration, receiver2);
    check(aborted.begin({7}, {2}, {1}, 2), "begin second handoff");
    RegionStateSnapshot retry_snapshot{{7}, {2}, 2, 20, {}};
    auto retry_package = make_region_state_transfer(retry_snapshot, {1}, limits);
    check(retry_package.has_value(), "create retry snapshot package");
    check(retry_package && aborted.begin_snapshot(retry_package->manifest),
          "begin snapshot before abort");
    check(receiver2.active(), "receiver buffers the in-flight snapshot");
    check(!aborted.abort([] { return false; }), "failed source release remains retryable");
    check(aborted.phase() == RegionHandoffPhase::AbortPendingRelease,
          "abort waits for source release");
    check(!receiver2.active() && receiver2.received_bytes() == 0,
          "abort immediately clears buffered snapshot transfer state");
    check(aborted.abort([] { return true; }), "retry source release");
    check(aborted.phase() == RegionHandoffPhase::Aborted, "aborted phase");
    check(retry_package && receiver2.begin(retry_package->manifest),
          "receiver accepts a fresh transfer after abort");
    receiver2.cancel();
    lease = authority.lease({7});
    check(lease && lease->owner == ServerID{2} && lease->epoch == 2,
          "abort preserves current authority and epoch");
    check(migration.is_authority({7}, {2}, 2), "old target remains authoritative after abort");

    // Omitting the optional client-rebind callback on the initial commit is a
    // supported path and must not leave activation permanently blocked.
    check(migration.assign_region({8}, {1}), "assign independent region for no-callback handoff");
    RegionStateTransferReceiver receiver3({2}, {1}, 1, limits);
    RegionHandoffCoordinator no_callback(migration, receiver3);
    check(no_callback.begin({8}, {1}, {2}, 1), "begin handoff without client callback");
    RegionStateSnapshot no_callback_snapshot{{8}, {1}, 1, 30, {}};
    auto no_callback_package = make_region_state_transfer(no_callback_snapshot, {2}, limits);
    check(no_callback_package.has_value(), "create no-callback snapshot package");
    check(no_callback_package && no_callback.begin_snapshot(no_callback_package->manifest),
          "begin no-callback snapshot");
    if (no_callback_package) {
        for (std::size_t i = 0; i < no_callback_package->chunks.size(); ++i)
            no_callback.accept_snapshot_chunk(i, no_callback_package->chunks[i]);
    }
    check(no_callback.stage_snapshot([](const RegionStateSnapshot&) { return true; }),
          "stage no-callback snapshot");
    check(no_callback.freeze_source([] { return true; }), "freeze no-callback source");
    check(no_callback.seal_final_delta(30), "seal no-callback final delta");
    check(no_callback.commit_authority(), "commit authority with omitted optional callback");
    check(no_callback.activate_target([] { return true; }),
          "activate target when optional callback was omitted");


    // Journal-enabled coordinator persists source-freeze intent before calling the host.
    RegionAuthority journal_authority;
    WorldRegionDirectory journal_directory;
    RegionMigrationCoordinator journal_migration(journal_authority, journal_directory);
    check(journal_directory.register_server({11}), "register journal source");
    check(journal_directory.register_server({12}), "register journal target");
    check(journal_migration.assign_region({17}, {11}), "assign journal source");
    RegionStateTransferReceiver journal_receiver({12}, {11}, 1, limits);
    MemoryJournalStore journal_store;
    RegionHandoffJournal journal;
    RegionHandoffCoordinator journal_handoff(journal_migration, journal_receiver, journal, journal_store, 17001);
    check(journal_handoff.begin({17}, {11}, {12}, 1), "begin journal-enabled handoff");
    RegionStateSnapshot journal_snapshot{{17}, {11}, 1, 70, {}};
    auto journal_package = make_region_state_transfer(journal_snapshot, {12}, limits);
    check(journal_package && journal_handoff.begin_snapshot(journal_package->manifest), "begin journal snapshot");
    if (journal_package) {
        for (std::size_t i = 0; i < journal_package->chunks.size(); ++i)
            journal_handoff.accept_snapshot_chunk(i, journal_package->chunks[i]);
    }
    check(journal_handoff.stage_snapshot([](const RegionStateSnapshot&) { return true; }), "stage journal snapshot");
    int freeze_attempts = 0;
    check(!journal_handoff.freeze_source([&] { ++freeze_attempts; return false; }), "failed freeze callback is a definite no-op");
    RegionHandoffJournal recovered_journal;
    check(recovered_journal.recover(journal_store), "recover journal after freeze intent");
    auto freeze_record = recovered_journal.latest(17001, {17}, {11}, {12}, 1);
    check(freeze_record && freeze_record->event == RegionHandoffJournalEvent::SourceFreezeIntent, "freeze intent persisted before callback success");
    check(journal_handoff.freeze_source([&] { ++freeze_attempts; return true; }), "retry source freeze after no-op failure");
    check(freeze_attempts == 2, "freeze callback retried without duplicating intent");
    check(recovered_journal.recover(journal_store), "recover completed freeze");
    freeze_record = recovered_journal.latest(17001, {17}, {11}, {12}, 1);
    check(freeze_record && freeze_record->event == RegionHandoffJournalEvent::SourceFrozen, "source frozen milestone persisted");

    check(journal_handoff.seal_final_delta(70), "seal journal final delta");
    check(journal_handoff.commit_authority(), "commit journal-enabled authority");
    auto committed_lease = journal_authority.lease({17});
    check(committed_lease && committed_lease->owner == ServerID{12} && committed_lease->epoch == 2,
          "authority moves only after durable commit intent");
    check(recovered_journal.recover(journal_store), "recover committed authority journal");
    auto commit_record = recovered_journal.latest(17001, {17}, {11}, {12}, 1);
    check(commit_record && commit_record->event == RegionHandoffJournalEvent::AuthorityCommitted &&
          commit_record->final_delta_sequence == 70, "authority commit milestone and final sequence persisted");
    check(!journal_handoff.activate_target([] { return false; }), "no-op target activation failure remains retryable");
    check(recovered_journal.recover(journal_store), "recover activation intent");
    auto activation_record = recovered_journal.latest(17001, {17}, {11}, {12}, 1);
    check(activation_record && activation_record->event == RegionHandoffJournalEvent::ActivationIntent,
          "activation intent persisted before target callback");
    check(journal_handoff.activate_target([&] {
        auto latest = recovered_journal.latest(17001, {17}, {11}, {12}, 1);
        return latest && latest->event == RegionHandoffJournalEvent::ActivationIntent;
    }), "target activation callback observes durable intent");
    check(recovered_journal.recover(journal_store), "recover activated journal");
    commit_record = recovered_journal.latest(17001, {17}, {11}, {12}, 1);
    check(commit_record && commit_record->event == RegionHandoffJournalEvent::Activated,
          "activation milestone persisted");
    check(!journal_handoff.abort([] { return true; }), "journal handoff cannot abort after authority commit");

    // A throwing delta callback may have partially changed target staging. Persist
    // ReconciliationRequired and poison the coordinator instead of allowing a retry.
    RegionAuthority delta_authority;
    WorldRegionDirectory delta_directory;
    RegionMigrationCoordinator delta_migration(delta_authority, delta_directory);
    check(delta_directory.register_server({33}), "register delta source");
    check(delta_directory.register_server({34}), "register delta target");
    check(delta_migration.assign_region({39}, {33}), "assign delta region");
    RegionStateTransferReceiver delta_receiver({34}, {33}, 1, limits);
    MemoryJournalStore delta_store;
    RegionHandoffJournal delta_journal;
    RegionHandoffCoordinator delta_handoff(delta_migration, delta_receiver,
        delta_journal, delta_store, 39001);
    check(delta_handoff.begin({39}, {33}, {34}, 1), "begin throwing-delta handoff");
    RegionStateSnapshot delta_snapshot{{39}, {33}, 1, 100, {}};
    auto delta_package = make_region_state_transfer(delta_snapshot, {34}, limits);
    check(delta_package && delta_handoff.begin_snapshot(delta_package->manifest),
          "begin throwing-delta snapshot");
    if (delta_package) {
        for (std::size_t i = 0; i < delta_package->chunks.size(); ++i)
            delta_handoff.accept_snapshot_chunk(i, delta_package->chunks[i]);
    }
    check(delta_handoff.stage_snapshot([](const RegionStateSnapshot&) { return true; }),
          "stage throwing-delta snapshot");
    check(delta_handoff.freeze_source([] { return true; }),
          "freeze source before throwing delta");
    ReplicationBatch throwing_delta{ReplicationKind::Delta, 101, {}, {}, 0};
    int throwing_delta_calls = 0;
    check(!delta_handoff.apply_final_delta(throwing_delta, [&](const ReplicationBatch&) -> bool {
        ++throwing_delta_calls;
        throw 1;
    }), "convert throwing delta callback into reconciliation failure");
    check(throwing_delta_calls == 1 &&
          !delta_handoff.apply_final_delta(throwing_delta, [&](const ReplicationBatch&) {
              ++throwing_delta_calls;
              return true;
          }) && throwing_delta_calls == 1,
          "block retries after an ambiguous delta callback");
    RegionHandoffJournal delta_recovered;
    check(delta_recovered.recover(delta_store), "recover throwing-delta journal");
    auto ambiguous_delta = delta_recovered.latest(39001, {39}, {33}, {34}, 1);
    check(ambiguous_delta &&
          ambiguous_delta->event == RegionHandoffJournalEvent::ReconciliationRequired &&
          ambiguous_delta->snapshot_sequence == 100,
          "persist reconciliation marker for ambiguous delta application");

    // A throwing snapshot staging callback may have partially mutated the target's
    // isolated staging area. Persist reconciliation and block automatic retries.
    RegionAuthority stage_authority;
    WorldRegionDirectory stage_directory;
    RegionMigrationCoordinator stage_migration(stage_authority, stage_directory);
    check(stage_directory.register_server({43}), "register snapshot-stage source");
    check(stage_directory.register_server({44}), "register snapshot-stage target");
    check(stage_migration.assign_region({49}, {43}), "assign snapshot-stage region");
    RegionStateTransferReceiver stage_receiver({44}, {43}, 1, limits);
    MemoryJournalStore stage_store;
    RegionHandoffJournal stage_journal;
    RegionHandoffCoordinator stage_handoff(stage_migration, stage_receiver,
        stage_journal, stage_store, 49001);
    check(stage_handoff.begin({49}, {43}, {44}, 1), "begin throwing snapshot-stage handoff");
    RegionStateSnapshot stage_snapshot{{49}, {43}, 1, 120, {}};
    auto stage_package = make_region_state_transfer(stage_snapshot, {44}, limits);
    check(stage_package && stage_handoff.begin_snapshot(stage_package->manifest),
          "begin throwing snapshot-stage transfer");
    if (stage_package) for (std::size_t i = 0; i < stage_package->chunks.size(); ++i)
        stage_handoff.accept_snapshot_chunk(i, stage_package->chunks[i]);
    int stage_calls = 0;
    check(!stage_handoff.stage_snapshot([&](const RegionStateSnapshot&) -> bool {
        ++stage_calls;
        throw 1;
    }), "throwing snapshot-stage callback is quarantined");
    check(stage_calls == 1 &&
          !stage_handoff.stage_snapshot([&](const RegionStateSnapshot&) {
              ++stage_calls;
              return true;
          }) && stage_calls == 1,
          "ambiguous snapshot staging blocks automatic retry");
    RegionHandoffJournal stage_recovered;
    check(stage_recovered.recover(stage_store), "recover ambiguous snapshot-stage journal");
    auto ambiguous_stage = stage_recovered.latest(49001, {49}, {43}, {44}, 1);
    check(ambiguous_stage &&
          ambiguous_stage->event == RegionHandoffJournalEvent::ReconciliationRequired &&
          ambiguous_stage->snapshot_sequence == 120,
          "persist reconciliation marker for ambiguous snapshot staging");

    // An indeterminate durable snapshot write may have published the record.
    // Persist a reconciliation marker rather than leaving only a Begun milestone.
    RegionAuthority storage_authority;
    WorldRegionDirectory storage_directory;
    RegionMigrationCoordinator storage_migration(storage_authority, storage_directory);
    check(storage_directory.register_server({45}), "register snapshot-storage source");
    check(storage_directory.register_server({46}), "register snapshot-storage target");
    check(storage_migration.assign_region({50}, {45}), "assign snapshot-storage region");
    RegionStateTransferReceiver storage_receiver({46}, {45}, 1, limits);
    MemoryJournalStore storage_journal_store;
    RegionHandoffJournal storage_journal;
    IndeterminateSnapshotStore snapshot_store;
    RegionHandoffCoordinator storage_handoff(storage_migration, storage_receiver,
        storage_journal, storage_journal_store, snapshot_store, 50001);
    check(storage_handoff.begin({50}, {45}, {46}, 1),
          "begin indeterminate snapshot-storage handoff");
    RegionStateSnapshot storage_snapshot{{50}, {45}, 1, 130, {}};
    auto storage_package = make_region_state_transfer(storage_snapshot, {46}, limits);
    check(storage_package && storage_handoff.begin_snapshot(storage_package->manifest),
          "begin indeterminate snapshot-storage transfer");
    if (storage_package) for (std::size_t i = 0; i < storage_package->chunks.size(); ++i)
        storage_handoff.accept_snapshot_chunk(i, storage_package->chunks[i]);
    int storage_stage_calls = 0;
    check(!storage_handoff.stage_snapshot([&](const RegionStateSnapshot&) {
        ++storage_stage_calls;
        return true;
    }), "indeterminate snapshot persistence blocks staging");
    check(snapshot_store.write_calls == 1 && storage_stage_calls == 0,
          "indeterminate snapshot persistence never invokes host staging");
    RegionHandoffJournal storage_recovered;
    check(storage_recovered.recover(storage_journal_store),
          "recover indeterminate snapshot-storage journal");
    auto ambiguous_storage = storage_recovered.latest(50001, {50}, {45}, {46}, 1);
    check(ambiguous_storage &&
          ambiguous_storage->event == RegionHandoffJournalEvent::ReconciliationRequired &&
          ambiguous_storage->snapshot_sequence == 130,
          "persist reconciliation marker for indeterminate snapshot storage");

    // If the reconciliation marker itself cannot be written, keep the coordinator
    // quarantined. Recovery sees the last durable Begun record and must use the
    // pre-fence host-decision path rather than assuming the snapshot was staged.
    RegionAuthority marker_failure_authority;
    WorldRegionDirectory marker_failure_directory;
    RegionMigrationCoordinator marker_failure_migration(
        marker_failure_authority, marker_failure_directory);
    check(marker_failure_directory.register_server({47}), "register marker-failure source");
    check(marker_failure_directory.register_server({48}), "register marker-failure target");
    check(marker_failure_migration.assign_region({51}, {47}), "assign marker-failure region");
    RegionStateTransferReceiver marker_failure_receiver({48}, {47}, 1, limits);
    MemoryJournalStore marker_failure_journal_store;
    RegionHandoffJournal marker_failure_journal;
    IndeterminateSnapshotStore marker_failure_snapshot_store;
    RegionHandoffCoordinator marker_failure_handoff(marker_failure_migration,
        marker_failure_receiver, marker_failure_journal, marker_failure_journal_store,
        marker_failure_snapshot_store, 51001);
    check(marker_failure_handoff.begin({51}, {47}, {48}, 1),
          "begin reconciliation-marker failure handoff");
    RegionStateSnapshot marker_failure_snapshot{{51}, {47}, 1, 140, {}};
    auto marker_failure_package = make_region_state_transfer(marker_failure_snapshot, {48}, limits);
    check(marker_failure_package &&
          marker_failure_handoff.begin_snapshot(marker_failure_package->manifest),
          "begin reconciliation-marker failure transfer");
    if (marker_failure_package)
        for (std::size_t i = 0; i < marker_failure_package->chunks.size(); ++i)
            marker_failure_handoff.accept_snapshot_chunk(i, marker_failure_package->chunks[i]);
    marker_failure_journal_store.fail_on_append_call = 2;
    int marker_failure_stage_calls = 0;
    check(!marker_failure_handoff.stage_snapshot([&](const RegionStateSnapshot&) {
        ++marker_failure_stage_calls;
        return true;
    }), "failed reconciliation marker write keeps snapshot handoff blocked");
    check(marker_failure_snapshot_store.write_calls == 1 && marker_failure_stage_calls == 0,
          "failed reconciliation marker never invokes staging callback");
    check(!marker_failure_handoff.stage_snapshot([&](const RegionStateSnapshot&) {
        ++marker_failure_stage_calls;
        return true;
    }) && marker_failure_snapshot_store.write_calls == 1 && marker_failure_stage_calls == 0,
          "failed reconciliation marker blocks retries");
    RegionHandoffJournal marker_failure_recovered;
    check(marker_failure_recovered.recover(marker_failure_journal_store),
          "recover journal after reconciliation-marker write failure");
    auto marker_failure_record = marker_failure_recovered.latest(51001, {51}, {47}, {48}, 1);
    check(marker_failure_record && marker_failure_record->event == RegionHandoffJournalEvent::Begun,
          "failed marker leaves only the last confirmed Begun milestone");

    const std::optional<RegionLease> marker_failure_source_lease{RegionLease{{47}, 1}};
    const std::optional<RegionRoute> marker_failure_source_route{
        RegionRoute{{51}, {47}, 1, RegionRouteStatus::Migrating, {48}}};
    check(assess_region_handoff_recovery(marker_failure_record,
              marker_failure_source_lease, marker_failure_source_route) ==
              RegionHandoffRecoveryDisposition::PreFenceNeedsHostDecision,
          "unmarked indeterminate snapshot remains a pre-fence host decision");

    // A throwing client-scope rebind may have partially changed subscriptions.
    // It must be journaled as ambiguous and must not be retried automatically.
    RegionAuthority notify_authority;
    WorldRegionDirectory notify_directory;
    RegionMigrationCoordinator notify_migration(notify_authority, notify_directory);
    check(notify_directory.register_server({35}), "register notification source");
    check(notify_directory.register_server({36}), "register notification target");
    check(notify_migration.assign_region({40}, {35}), "assign notification region");
    RegionStateTransferReceiver notify_receiver({36}, {35}, 1, limits);
    MemoryJournalStore notify_store;
    RegionHandoffJournal notify_journal;
    RegionHandoffCoordinator notify_handoff(notify_migration, notify_receiver,
        notify_journal, notify_store, 40001);
    check(notify_handoff.begin({40}, {35}, {36}, 1), "begin notification handoff");
    RegionStateSnapshot notify_snapshot{{40}, {35}, 1, 110, {}};
    auto notify_package = make_region_state_transfer(notify_snapshot, {36}, limits);
    check(notify_package && notify_handoff.begin_snapshot(notify_package->manifest),
          "begin notification snapshot");
    if (notify_package) for (std::size_t i = 0; i < notify_package->chunks.size(); ++i)
        notify_handoff.accept_snapshot_chunk(i, notify_package->chunks[i]);
    check(notify_handoff.stage_snapshot([](const RegionStateSnapshot&) { return true; }),
          "stage notification snapshot");
    check(notify_handoff.freeze_source([] { return true; }), "freeze notification source");
    check(notify_handoff.seal_final_delta(110), "seal notification delta");
    int notify_calls = 0;
    check(!notify_handoff.commit_authority([&](RegionID, ServerID, std::uint64_t) -> bool {
        ++notify_calls;
        throw 1;
    }), "throwing client notification is ambiguous");
    check(notify_calls == 1 &&
          !notify_handoff.commit_authority([&](RegionID, ServerID, std::uint64_t) {
              ++notify_calls;
              return true;
          }) && notify_calls == 1,
          "ambiguous client notification blocks automatic retry");
    RegionHandoffJournal notify_recovered;
    check(notify_recovered.recover(notify_store), "recover ambiguous notification journal");
    auto ambiguous_notification = notify_recovered.latest(40001, {40}, {35}, {36}, 1);
    check(ambiguous_notification &&
          ambiguous_notification->event == RegionHandoffJournalEvent::ReconciliationRequired &&
          ambiguous_notification->final_delta_sequence == 110,
          "persist reconciliation marker for ambiguous client notification");

    // An ambiguous activation callback is quarantined and cannot be retried.
    RegionAuthority activation_authority;
    WorldRegionDirectory activation_directory;
    RegionMigrationCoordinator activation_migration(activation_authority, activation_directory);
    check(activation_directory.register_server({31}), "register activation source");
    check(activation_directory.register_server({32}), "register activation target");
    check(activation_migration.assign_region({37}, {31}), "assign activation source");
    RegionStateTransferReceiver activation_receiver({32}, {31}, 1, limits);
    MemoryJournalStore activation_store;
    RegionHandoffJournal activation_journal;
    RegionHandoffCoordinator activation_handoff(activation_migration, activation_receiver, activation_journal, activation_store, 37001);
    check(activation_handoff.begin({37}, {31}, {32}, 1), "begin activation handoff");
    RegionStateSnapshot activation_snapshot{{37}, {31}, 1, 90, {}};
    auto activation_package = make_region_state_transfer(activation_snapshot, {32}, limits);
    check(activation_package && activation_handoff.begin_snapshot(activation_package->manifest), "begin activation snapshot");
    if (activation_package) for (std::size_t i = 0; i < activation_package->chunks.size(); ++i)
        activation_handoff.accept_snapshot_chunk(i, activation_package->chunks[i]);
    check(activation_handoff.stage_snapshot([](const RegionStateSnapshot&) { return true; }), "stage activation snapshot");
    check(activation_handoff.freeze_source([] { return true; }), "freeze activation source");
    check(activation_handoff.seal_final_delta(90), "seal activation delta");
    check(activation_handoff.commit_authority(), "commit activation authority");
    int activation_calls = 0;
    check(!activation_handoff.activate_target([&]() -> bool { ++activation_calls; throw 1; }),
          "throwing activation callback is ambiguous");
    check(activation_calls == 1 && !activation_handoff.activate_target([&] { ++activation_calls; return true; }),
          "ambiguous activation blocks retry");
    RegionHandoffJournal activation_recovered;
    check(activation_recovered.recover(activation_store), "recover ambiguous activation history");
    auto ambiguous_activation = activation_recovered.latest(37001, {37}, {31}, {32}, 1);
    check(ambiguous_activation && ambiguous_activation->event == RegionHandoffJournalEvent::ReconciliationRequired,
          "ambiguous activation ends in reconciliation-required event");

    // Abort intent must be durable before directory rollback and source release.
    RegionAuthority abort_authority;
    WorldRegionDirectory abort_directory;
    RegionMigrationCoordinator abort_migration(abort_authority, abort_directory);
    check(abort_directory.register_server({21}), "register abort source");
    check(abort_directory.register_server({22}), "register abort target");
    check(abort_migration.assign_region({27}, {21}), "assign abort source");
    RegionStateTransferReceiver abort_receiver({22}, {21}, 1, limits);
    MemoryJournalStore abort_store;
    RegionHandoffJournal abort_journal;
    RegionHandoffCoordinator abort_handoff(abort_migration, abort_receiver, abort_journal, abort_store, 27001);
    check(abort_handoff.begin({27}, {21}, {22}, 1), "begin abort-journal handoff");
    RegionStateSnapshot abort_snapshot{{27}, {21}, 1, 80, {}};
    auto abort_package = make_region_state_transfer(abort_snapshot, {22}, limits);
    check(abort_package && abort_handoff.begin_snapshot(abort_package->manifest), "begin abort-journal snapshot");
    if (abort_package) {
        for (std::size_t i = 0; i < abort_package->chunks.size(); ++i)
            abort_handoff.accept_snapshot_chunk(i, abort_package->chunks[i]);
    }
    check(abort_handoff.stage_snapshot([](const RegionStateSnapshot&) { return true; }), "stage abort-journal snapshot");
    check(abort_handoff.freeze_source([] { return true; }), "freeze abort-journal source");
    check(!abort_handoff.abort([] { return false; }), "failed source release remains retryable after intent");
    RegionHandoffJournal abort_recovered;
    check(abort_recovered.recover(abort_store), "recover abort intent before source release completes");
    auto abort_record = abort_recovered.latest(27001, {27}, {21}, {22}, 1);
    check(abort_record && abort_record->event == RegionHandoffJournalEvent::AbortIntent,
          "abort intent persisted before release callback");
    auto abort_route = abort_migration.lookup({27});
    check(abort_route && abort_route->status == RegionRouteStatus::Active && abort_route->owner == ServerID{21},
          "abort restores source route before release retry");
    check(abort_handoff.abort([] { return true; }), "retry source release and finish journaled abort");
    check(abort_recovered.recover(abort_store), "recover completed abort journal");
    abort_record = abort_recovered.latest(27001, {27}, {21}, {22}, 1);
    check(abort_record && abort_record->event == RegionHandoffJournalEvent::Aborted,
          "completed abort milestone persisted");


    // If migration preflight fails after Begun was persisted, failure to persist
    // the terminal Aborted record poisons this coordinator instead of permitting reuse.
    RegionAuthority begin_failure_authority;
    WorldRegionDirectory begin_failure_directory;
    RegionMigrationCoordinator begin_failure_migration(begin_failure_authority, begin_failure_directory);
    check(begin_failure_directory.register_server({41}), "register begin-failure source");
    check(begin_failure_directory.register_server({42}), "register begin-failure target");
    check(begin_failure_migration.assign_region({47}, {41}), "assign begin-failure source");
    check(begin_failure_directory.set_server_availability({42}, ServerAvailability::Offline),
          "take begin-failure target offline");
    RegionStateTransferReceiver begin_failure_receiver({42}, {41}, 1, limits);
    MemoryJournalStore begin_failure_store;
    begin_failure_store.fail_on_append_call = 2; // Begun succeeds; Aborted is definitely not written.
    RegionHandoffJournal begin_failure_journal;
    RegionHandoffCoordinator begin_failure_handoff(begin_failure_migration, begin_failure_receiver,
        begin_failure_journal, begin_failure_store, 47001);
    check(!begin_failure_handoff.begin({47}, {41}, {42}, 1),
          "offline target fails migration preflight");
    check(!begin_failure_handoff.begin({47}, {41}, {42}, 1),
          "failed terminal journal append blocks coordinator reuse");
    RegionHandoffJournal begin_failure_recovered;
    check(begin_failure_recovered.recover(begin_failure_store),
          "durable Begun tail remains readable for host reconciliation");
    auto begin_failure_record = begin_failure_recovered.latest(47001, {47}, {41}, {42}, 1);
    check(begin_failure_record && begin_failure_record->event == RegionHandoffJournalEvent::Begun,
          "failed Aborted append does not fabricate a terminal journal record");


    // Recovery assessment is read-only and cross-checks journal phase against the
    // authoritative lease and local route before the host chooses a recovery action.
    RegionHandoffJournalRecord recovery_record;
    recovery_record.transfer_id = 51001;
    recovery_record.region = {51};
    recovery_record.source = {51};
    recovery_record.target = {52};
    recovery_record.source_epoch = 4;
    recovery_record.event = RegionHandoffJournalEvent::ActivationIntent;
    recovery_record.snapshot_sequence = 100;
    recovery_record.final_delta_sequence = 105;
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{52}, 5},
        RegionRoute{RegionID{51}, ServerID{52}, 5, RegionRouteStatus::Active, {}})
        == RegionHandoffRecoveryDisposition::StateMismatch,
        "recovery assessment rejects records without a durable journal sequence");
    recovery_record.sequence = 1;
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{51}, 4},
        RegionRoute{RegionID{51}, ServerID{51}, 4, RegionRouteStatus::Migrating, ServerID{52}})
        == RegionHandoffRecoveryDisposition::StateMismatch,
        "activation intent cannot coexist with old authority");
    recovery_record.event = RegionHandoffJournalEvent::ReconciliationRequired;
    check(assess_region_handoff_recovery(recovery_record, std::nullopt, std::nullopt)
        == RegionHandoffRecoveryDisposition::ReconciliationRequiredNeedsHostInspection,
        "reconciliation marker remains host-inspection state when lease and route are unavailable");
    recovery_record.event = RegionHandoffJournalEvent::AuthorityCommitIntent;
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{51}, 4},
        RegionRoute{RegionID{51}, ServerID{51}, 4, RegionRouteStatus::Migrating, ServerID{52}})
        == RegionHandoffRecoveryDisposition::CommitIntentNotAppliedNeedsReconciliation,
        "authority commit intent with old lease requires reconciliation");
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{51}, 4},
        RegionRoute{RegionID{51}, ServerID{51}, 4, RegionRouteStatus::Migrating, ServerID{53}})
        == RegionHandoffRecoveryDisposition::StateMismatch,
        "authority commit intent rejects a route migrating to a different target");
    recovery_record.event = RegionHandoffJournalEvent::ActivationIntent;
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{52}, 5},
        RegionRoute{RegionID{51}, ServerID{52}, 5, RegionRouteStatus::Active, {}})
        == RegionHandoffRecoveryDisposition::AuthorityCommittedAwaitingActivation,
        "new authority with activation intent awaits host activation reconciliation");
    recovery_record.event = RegionHandoffJournalEvent::Activated;
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{52}, 5},
        RegionRoute{RegionID{51}, ServerID{52}, 5, RegionRouteStatus::Active, {}})
        == RegionHandoffRecoveryDisposition::TerminalActivated,
        "activated history agrees with target lease and route");
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{52}, 5},
        RegionRoute{RegionID{51}, ServerID{52}, 5, RegionRouteStatus::Active, ServerID{53}})
        == RegionHandoffRecoveryDisposition::StateMismatch,
        "activated history rejects a target route retaining a migration target");
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{52}, 5},
        RegionRoute{RegionID{51}, ServerID{52}, 5, RegionRouteStatus::Migrating, ServerID{53}})
        == RegionHandoffRecoveryDisposition::StateMismatch,
        "activated history rejects a target route that is still migrating");
    recovery_record.event = RegionHandoffJournalEvent::Aborted;
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{51}, 4},
        RegionRoute{RegionID{51}, ServerID{51}, 4, RegionRouteStatus::Active, {}})
        == RegionHandoffRecoveryDisposition::TerminalAborted,
        "aborted history agrees with source lease and route");
    recovery_record.event = RegionHandoffJournalEvent::Begun;
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{51}, 4},
        RegionRoute{RegionID{51}, ServerID{51}, 4, RegionRouteStatus::Migrating, ServerID{53}})
        == RegionHandoffRecoveryDisposition::StateMismatch,
        "pre-fence recovery rejects a migration route pointing at another target");
    recovery_record.event = RegionHandoffJournalEvent::AbortIntent;
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{51}, 4},
        RegionRoute{RegionID{51}, ServerID{51}, 4, RegionRouteStatus::Migrating, ServerID{53}})
        == RegionHandoffRecoveryDisposition::StateMismatch,
        "abort recovery rejects a migration route pointing at another target");
    recovery_record.event = RegionHandoffJournalEvent::AuthorityCommitIntent;
    recovery_record.event = RegionHandoffJournalEvent::ReconciliationRequired;
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{51}, 4},
        RegionRoute{RegionID{51}, ServerID{51}, 4, RegionRouteStatus::Migrating, ServerID{52}})
        == RegionHandoffRecoveryDisposition::ReconciliationRequiredNeedsHostInspection,
        "reconciliation marker with old authority requires host inspection");
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{52}, 5},
        RegionRoute{RegionID{51}, ServerID{52}, 5, RegionRouteStatus::Active, {}})
        == RegionHandoffRecoveryDisposition::ReconciliationRequiredNeedsHostInspection,
        "reconciliation marker with target authority also requires host inspection");
    recovery_record.event = RegionHandoffJournalEvent::FinalDeltaSealed;
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{52}, 5},
        RegionRoute{RegionID{51}, ServerID{52}, 5, RegionRouteStatus::Active, {}})
        == RegionHandoffRecoveryDisposition::StateMismatch,
        "final-delta-sealed record cannot coexist with target authority before commit intent");
    recovery_record.event = RegionHandoffJournalEvent::AuthorityCommitIntent;
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{52}, 5},
        RegionRoute{RegionID{51}, ServerID{52}, 5, RegionRouteStatus::Active, {}})
        == RegionHandoffRecoveryDisposition::AuthorityCommittedAwaitingActivation,
        "authority commit intent with target lease reflects completed authority transfer");
    check(assess_region_handoff_recovery(recovery_record,
        RegionLease{ServerID{52}, 5},
        RegionRoute{RegionID{53}, ServerID{52}, 5, RegionRouteStatus::Active, {}})
        == RegionHandoffRecoveryDisposition::StateMismatch,
        "route for a different region is rejected even with matching owner and epoch");
    check(assess_region_handoff_recovery(std::nullopt, std::nullopt, std::nullopt)
        == RegionHandoffRecoveryDisposition::NoJournalRecord,
        "missing journal record is reported without mutation");

    // Durable coordinator appends acquire the shared process lock for the write,
    // pass it through to the store, and release only locks they acquired themselves.
    const auto lock_path = std::filesystem::temp_directory_path() /
        "dwe-region-handoff-coordinator-lock-test.lock";
    std::error_code lock_cleanup_error;
    std::filesystem::remove(lock_path, lock_cleanup_error);
    {
        RegionAuthority locked_authority;
        WorldRegionDirectory locked_directory;
        RegionMigrationCoordinator locked_migration(locked_authority, locked_directory);
        check(locked_directory.register_server({61}), "register locked source");
        check(locked_directory.register_server({62}), "register locked target");
        check(locked_migration.assign_region({67}, {61}), "assign locked source region");
        RegionStateTransferReceiver locked_receiver({62}, {61}, 1, limits);
        RegionHandoffJournal locked_journal;
        MemoryJournalStore locked_store;
        FileRegionHandoffJournalCoordinationLock coordination_lock(lock_path);
        RegionHandoffCoordinator locked_handoff(locked_migration, locked_receiver,
            locked_journal, locked_store, 67001, &coordination_lock);
        check(locked_handoff.begin({67}, {61}, {62}, 1),
              "durable coordinator begins while holding journal lock during append");
        check(locked_store.append_observed_with_lock,
              "durable coordinator passes owned coordination lock to journal store");
        check(!coordination_lock.owns_lock(),
              "durable coordinator releases only its temporary append lock");
    }
    {
        RegionAuthority caller_authority;
        WorldRegionDirectory caller_directory;
        RegionMigrationCoordinator caller_migration(caller_authority, caller_directory);
        check(caller_directory.register_server({71}), "register caller-locked source");
        check(caller_directory.register_server({72}), "register caller-locked target");
        check(caller_migration.assign_region({77}, {71}), "assign caller-locked source region");
        RegionStateTransferReceiver caller_receiver({72}, {71}, 1, limits);
        RegionHandoffJournal caller_journal;
        MemoryJournalStore caller_store;
        FileRegionHandoffJournalCoordinationLock caller_lock(lock_path);
        check(caller_lock.lock() == FileRegionHandoffJournalLockResult::Acquired,
              "host acquires journal lock before coordinator append");
        RegionHandoffCoordinator caller_locked_handoff(caller_migration, caller_receiver,
            caller_journal, caller_store, 77001, &caller_lock);
        check(caller_locked_handoff.begin({77}, {71}, {72}, 1),
              "coordinator appends while host retains journal lock");
        check(caller_store.append_observed_with_lock,
              "caller-held lock reaches journal store");
        check(caller_lock.owns_lock(),
              "coordinator preserves lock acquired by host");
        caller_lock.unlock();
    }
    std::filesystem::remove(lock_path, lock_cleanup_error);

    // Startup assessment groups only unresolved transfers for the same region.
    // A terminal handoff is retained in history but must not create a false conflict.
    {
        RegionAuthority startup_authority;
        WorldRegionDirectory startup_directory;
        check(startup_directory.register_server({81}), "register startup assessment source");
        check(startup_directory.register_server({82}), "register startup assessment first target");
        check(startup_directory.register_server({83}), "register startup assessment conflicting target");
        check(startup_authority.assign({88}, {81}), "assign startup assessment authority");
        check(startup_directory.assign_region({88}, {81}, 1),
              "assign startup assessment route");

        MemoryJournalStore startup_store;
        RegionHandoffJournal startup_journal;
        RegionHandoffJournalRecord terminal_record;
        terminal_record.transfer_id = 88001;
        terminal_record.region = {88};
        terminal_record.source = {81};
        terminal_record.target = {82};
        terminal_record.source_epoch = 1;
        check(startup_journal.append(startup_store, terminal_record),
              "append terminal-conflict fixture Begun milestone");
        terminal_record.event = RegionHandoffJournalEvent::Aborted;
        check(startup_journal.append(startup_store, terminal_record),
              "append terminal-conflict fixture Aborted milestone");

        RegionHandoffJournalRecord unresolved_record;
        unresolved_record.transfer_id = 88002;
        unresolved_record.region = {88};
        unresolved_record.source = {81};
        unresolved_record.target = {82};
        unresolved_record.source_epoch = 1;
        check(startup_journal.append(startup_store, unresolved_record),
              "append first unresolved startup transfer");
        unresolved_record.transfer_id = 88003;
        unresolved_record.target = {83};
        check(startup_journal.append(startup_store, unresolved_record),
              "append second unresolved startup transfer");

        IndeterminateSnapshotStore startup_snapshots;
        RegionSnapshotStoreInspection startup_inspection;
        startup_inspection.health = RegionSnapshotStoreHealth::Healthy;
        const auto startup_assessment = assess_region_handoff_startup_read_only(
            startup_inspection, startup_journal, startup_snapshots,
            startup_authority, startup_directory);
        check(startup_assessment.transfers.size() == 3,
              "startup assessment includes every latest transfer record");
        check(startup_assessment.snapshot_reconciliation.consistent(),
              "empty healthy snapshot inventory reconciles without findings");
        check(startup_assessment.conflicting_regions.size() == 1 &&
              startup_assessment.conflicting_regions.front().region == RegionID{88} &&
              startup_assessment.conflicting_regions.front().transfer_ids ==
                  std::vector<std::uint64_t>{88002, 88003} &&
              startup_assessment.conflicting_regions.front().target_conflict &&
              !startup_assessment.conflicting_regions.front().source_conflict &&
              !startup_assessment.conflicting_regions.front().source_epoch_conflict,
              "startup conflict groups unresolved transfers and excludes terminal history");
        check(startup_assessment.transfers.front().disposition ==
                  RegionHandoffRecoveryDisposition::TerminalAborted,
              "terminal aborted transfer remains independently classified");
        check(startup_assessment.has_conflicting_transfers() &&
              startup_assessment.requires_host_inspection(),
              "unresolved same-region transfers require operator inspection");
        const auto startup_lease = startup_authority.lease({88});
        const auto startup_route = startup_directory.lookup({88});
        check(startup_lease && startup_lease->owner == ServerID{81} &&
              startup_lease->epoch == 1 && startup_route &&
              startup_route->owner == ServerID{81} && startup_route->epoch == 1 &&
              startup_route->status == RegionRouteStatus::Active &&
              startup_journal.next_sequence() == 5 && startup_store.append_calls == 4,
              "read-only startup assessment does not mutate authority, route, or journal");
    }

    // Startup assessment must expose a crash window where the durable authority
    // lease has moved but the process-local routing directory still names the source.
    {
        RegionAuthority disagreement_authority;
        WorldRegionDirectory disagreement_directory;
        check(disagreement_directory.register_server({91}),
              "register startup disagreement source");
        check(disagreement_directory.register_server({92}),
              "register startup disagreement target");
        check(disagreement_authority.assign({99}, {91}),
              "assign startup disagreement source lease");
        check(disagreement_directory.assign_region({99}, {91}, 1),
              "assign startup disagreement source route");
        check(disagreement_authority.transfer({99}, {91}, 1, {92}),
              "simulate authority fence before route publication");

        MemoryJournalStore disagreement_store;
        RegionHandoffJournal disagreement_journal;
        RegionHandoffJournalRecord disagreement_record;
        disagreement_record.transfer_id = 99001;
        disagreement_record.region = {99};
        disagreement_record.source = {91};
        disagreement_record.target = {92};
        disagreement_record.source_epoch = 1;
        check(disagreement_journal.append(disagreement_store, disagreement_record),
              "append startup disagreement handoff record");

        IndeterminateSnapshotStore disagreement_snapshots;
        RegionSnapshotStoreInspection disagreement_inspection;
        disagreement_inspection.health = RegionSnapshotStoreHealth::Healthy;
        const auto disagreement_assessment = assess_region_handoff_startup_read_only(
            disagreement_inspection, disagreement_journal, disagreement_snapshots,
            disagreement_authority, disagreement_directory);
        check(disagreement_assessment.transfers.size() == 1 &&
              disagreement_assessment.transfers.front().lease_matches_target &&
              disagreement_assessment.transfers.front().route_matches_source &&
              disagreement_assessment.transfers.front().lease_route_disagreement &&
              disagreement_assessment.transfers.front().requires_host_inspection(),
              "startup assessment flags authority fence before route publication");
        const auto disagreement_lease = disagreement_authority.lease({99});
        const auto disagreement_route = disagreement_directory.lookup({99});
        check(disagreement_lease && disagreement_lease->owner == ServerID{92} &&
              disagreement_lease->epoch == 2 && disagreement_route &&
              disagreement_route->owner == ServerID{91} && disagreement_route->epoch == 1 &&
              disagreement_journal.next_sequence() == 2 &&
              disagreement_store.append_calls == 1,
              "read-only disagreement assessment preserves split authority evidence");
    }

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region handoff coordinator tests: PASS\n";
    return failures ? 1 : 0;
}
