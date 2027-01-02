#include "dwe/world/RegionStateTransfer.h"
#include "dwe/world/RegionStateTransferFileStore.h"
#include "dwe/world/RegionSnapshotReconciliation.h"
#include "dwe/world/RegionHandoffStartupAssessment.h"

#include <chrono>
#include <atomic>
#include <algorithm>
#include <array>
#ifndef _WIN32
#include <poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <iostream>
#include <limits>
#include <map>
#include <span>
#include <vector>

using namespace dwe::world;

class MemoryHandoffJournalStore final : public IRegionHandoffJournalStore {
public:
    RegionHandoffJournalAppendResult append_and_flush(
        std::span<const std::uint8_t> bytes,
        const FileRegionHandoffJournalCoordinationLock* = nullptr) override {
        records.emplace_back(bytes.begin(), bytes.end());
        return RegionHandoffJournalAppendResult::Durable;
    }
    bool readable{true};
    bool read_all(std::vector<std::vector<std::uint8_t>>& out) override {
        if (!readable) return false;
        out = records;
        return true;
    }
    std::vector<std::vector<std::uint8_t>> records;
};

class MemoryRegionSnapshotStore final : public IRegionStateSnapshotStore {
public:
    RegionStateSnapshotStoreWriteResult next_result{RegionStateSnapshotStoreWriteResult::Durable};
    std::map<std::uint64_t, StoredRegionStateSnapshot> records;

    RegionStateSnapshotStoreWriteResult write(
        std::uint64_t id, const RegionStateTransferManifest& manifest,
        std::span<const std::uint8_t> payload) override {
        const auto result = next_result;
        next_result = RegionStateSnapshotStoreWriteResult::Durable;
        if (result != RegionStateSnapshotStoreWriteResult::Durable) return result;
        StoredRegionStateSnapshot candidate{manifest,
            std::vector<std::uint8_t>(payload.begin(), payload.end())};
        const auto it = records.find(id);
        if (it != records.end()) {
            const auto& old = it->second;
            const auto& a = old.manifest;
            const auto& b = manifest;
            const bool same_manifest =
                a.region == b.region && a.source == b.source && a.target == b.target &&
                a.source_epoch == b.source_epoch && a.sequence == b.sequence &&
                a.checksum == b.checksum && a.entity_count == b.entity_count &&
                a.payload_bytes == b.payload_bytes && a.chunk_count == b.chunk_count;
            if (!same_manifest || old.payload != candidate.payload)
                return RegionStateSnapshotStoreWriteResult::NotWritten;
            return RegionStateSnapshotStoreWriteResult::Durable;
        }
        records.emplace(id, std::move(candidate));
        return RegionStateSnapshotStoreWriteResult::Durable;
    }

    bool read(std::uint64_t id, StoredRegionStateSnapshot& out) const override {
        const auto it = records.find(id);
        if (it == records.end()) return false;
        out = it->second;
        return true;
    }
};

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    {
    check(region_snapshot_store_detail::file_size_unchanged(108, 108) &&
              !region_snapshot_store_detail::file_size_unchanged(108, 109) &&
              !region_snapshot_store_detail::file_size_unchanged(108, 107),
          "snapshot reader rejects records whose size changes during read");
        int sync_calls = 0;
        const auto linked = [] { return true; };
        const auto sync_ok = [&] { ++sync_calls; return true; };
        const auto sync_failed = [&] { ++sync_calls; return false; };
        check(region_snapshot_store_detail::classify_existing_record(
                  false, linked, sync_ok) == RegionStateSnapshotStoreWriteResult::NotWritten &&
                  sync_calls == 0,
              "conflicting existing snapshot skips directory durability confirmation");
        check(region_snapshot_store_detail::classify_existing_record(
                  true, [] { return false; }, sync_ok) ==
                      RegionStateSnapshotStoreWriteResult::Indeterminate &&
                  sync_calls == 0,
              "unlinked snapshot directory cannot be classified durable");
        check(region_snapshot_store_detail::classify_existing_record(
                  true, linked, sync_failed) ==
                      RegionStateSnapshotStoreWriteResult::Indeterminate &&
                  sync_calls == 1,
              "failed directory sync keeps idempotent snapshot retry indeterminate");
        check(region_snapshot_store_detail::classify_existing_record(
                  true, linked, sync_ok) == RegionStateSnapshotStoreWriteResult::Durable &&
                  sync_calls == 2,
              "successful directory sync confirms idempotent snapshot retry");
    }
    {
        const auto minimum_store_dir = std::filesystem::temp_directory_path() /
            ("dwe-snapshot-minimum-record-" + std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()));
        bool undersized_rejected = false;
        try {
            FileRegionStateSnapshotStore undersized(minimum_store_dir, 107);
        } catch (const std::invalid_argument&) {
            undersized_rejected = true;
        }
        check(undersized_rejected,
              "snapshot store rejects a maximum record size too small for the minimum valid payload");
        bool minimum_accepted = true;
        try {
            FileRegionStateSnapshotStore minimum(minimum_store_dir, 108);
        } catch (...) {
            minimum_accepted = false;
        }
        check(minimum_accepted,
              "snapshot store accepts the exact minimum record size of header, payload, and checksum");
        std::error_code cleanup_minimum_error;
        std::filesystem::remove_all(minimum_store_dir, cleanup_minimum_error);
        check(!cleanup_minimum_error, "remove minimum snapshot store configuration fixture");
    }

    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();

    // Journal lifecycle validation: event order and milestone sequence values
    // must remain immutable once durably recorded.
    {
        const auto make_record = [](std::uint64_t id) {
            RegionHandoffJournalRecord r;
            r.transfer_id = id;
            r.region = {7};
            r.source = {10};
            r.target = {20};
            r.source_epoch = 4;
            return r;
        };
        MemoryHandoffJournalStore valid_store;
        RegionHandoffJournal valid_journal;
        auto event = make_record(9700);
        check(valid_journal.append(valid_store, event), "journal accepts transfer begin");
        event.event = RegionHandoffJournalEvent::SnapshotStaged;
        event.snapshot_sequence = 12;
        check(valid_journal.append(valid_store, event), "journal accepts snapshot milestone");
        event.event = RegionHandoffJournalEvent::SourceFreezeIntent;
        check(valid_journal.append(valid_store, event), "journal accepts source freeze intent");
        event.event = RegionHandoffJournalEvent::SourceFrozen;
        check(valid_journal.append(valid_store, event), "journal accepts source frozen milestone");
        event.event = RegionHandoffJournalEvent::FinalDeltaSealed;
        event.final_delta_sequence = 14;
        check(valid_journal.append(valid_store, event), "journal accepts sealed final delta");
        event.event = RegionHandoffJournalEvent::AuthorityCommitIntent;
        check(valid_journal.append(valid_store, event), "journal accepts authority commit intent");
        event.event = RegionHandoffJournalEvent::AuthorityCommitted;
        check(valid_journal.append(valid_store, event), "journal accepts authority commit");
        event.event = RegionHandoffJournalEvent::ActivationIntent;
        check(valid_journal.append(valid_store, event), "journal accepts activation intent");
        event.event = RegionHandoffJournalEvent::Activated;
        check(valid_journal.append(valid_store, event), "journal accepts terminal activation");
        RegionHandoffJournal recovered_valid;
        check(recovered_valid.recover(valid_store) &&
                  recovered_valid.latest(9700, {7}, {10}, {20}, 4)->event ==
                      RegionHandoffJournalEvent::Activated,
              "journal recovers complete valid lifecycle");

        MemoryHandoffJournalStore duplicate_store;
        RegionHandoffJournal duplicate_journal;
        auto duplicate = make_record(9701);
        check(duplicate_journal.append(duplicate_store, duplicate), "seed duplicate-event journal");
        duplicate.event = RegionHandoffJournalEvent::SnapshotStaged;
        duplicate.snapshot_sequence = 12;
        check(duplicate_journal.append(duplicate_store, duplicate), "append first snapshot event");
        check(!duplicate_journal.append(duplicate_store, duplicate),
              "journal rejects repeated lifecycle event");

        MemoryHandoffJournalStore changed_snapshot_store;
        RegionHandoffJournal changed_snapshot_journal;
        auto changed = make_record(9702);
        check(changed_snapshot_journal.append(changed_snapshot_store, changed), "seed snapshot mutation journal");
        changed.event = RegionHandoffJournalEvent::SnapshotStaged;
        changed.snapshot_sequence = 12;
        check(changed_snapshot_journal.append(changed_snapshot_store, changed), "append immutable snapshot sequence");
        changed.event = RegionHandoffJournalEvent::SourceFreezeIntent;
        changed.snapshot_sequence = 13;
        check(!changed_snapshot_journal.append(changed_snapshot_store, changed),
              "journal rejects changed snapshot sequence");

        MemoryHandoffJournalStore changed_delta_store;
        RegionHandoffJournal changed_delta_journal;
        auto delta = make_record(9703);
        check(changed_delta_journal.append(changed_delta_store, delta), "seed final-delta mutation journal");
        delta.event = RegionHandoffJournalEvent::SnapshotStaged;
        delta.snapshot_sequence = 12;
        check(changed_delta_journal.append(changed_delta_store, delta), "append delta test snapshot");
        delta.event = RegionHandoffJournalEvent::SourceFrozen;
        check(changed_delta_journal.append(changed_delta_store, delta), "append source frozen for delta test");
        delta.event = RegionHandoffJournalEvent::FinalDeltaSealed;
        delta.final_delta_sequence = 14;
        check(changed_delta_journal.append(changed_delta_store, delta), "append first final delta sequence");
        delta.event = RegionHandoffJournalEvent::AuthorityCommitIntent;
        delta.final_delta_sequence = 15;
        check(!changed_delta_journal.append(changed_delta_store, delta),
              "journal rejects changed final-delta sequence");

        MemoryHandoffJournalStore terminal_store;
        RegionHandoffJournal terminal_journal;
        auto terminal = make_record(9704);
        check(terminal_journal.append(terminal_store, terminal), "seed terminal-conflict journal");
        terminal.event = RegionHandoffJournalEvent::Aborted;
        check(terminal_journal.append(terminal_store, terminal), "append aborted terminal event");
        terminal.event = RegionHandoffJournalEvent::ReconciliationRequired;
        check(!terminal_journal.append(terminal_store, terminal),
              "journal rejects conflicting terminal event");

        MemoryHandoffJournalStore interrupted_store;
        RegionHandoffJournal interrupted_writer;
        auto interrupted = make_record(9705);
        check(interrupted_writer.append(interrupted_store, interrupted), "seed interrupted journal");
        interrupted.event = RegionHandoffJournalEvent::SnapshotStaged;
        interrupted.snapshot_sequence = 12;
        check(interrupted_writer.append(interrupted_store, interrupted), "stage interrupted snapshot");
        interrupted.event = RegionHandoffJournalEvent::SourceFreezeIntent;
        check(interrupted_writer.append(interrupted_store, interrupted), "record interrupted freeze intent");
        RegionHandoffJournal interrupted_recovery;
        check(interrupted_recovery.recover(interrupted_store) &&
                  interrupted_recovery.latest(9705, {7}, {10}, {20}, 4)->event ==
                      RegionHandoffJournalEvent::SourceFreezeIntent &&
                  interrupted_recovery.next_sequence() == 4,
              "journal preserves valid interrupted prefix for host recovery");
        interrupted.event = RegionHandoffJournalEvent::SourceFrozen;
        check(interrupted_recovery.append(interrupted_store, interrupted),
              "journal can continue valid lifecycle after explicit recovery");

        MemoryHandoffJournalStore stale_store;
        RegionHandoffJournal stale_journal;
        auto stale_record = make_record(9706);
        check(stale_journal.append(stale_store, stale_record),
              "seed journal before failed second recovery");
        check(stale_journal.recover(stale_store) &&
                  stale_journal.transfer_count() == 1,
              "journal exposes records after successful recovery");
        stale_store.records.push_back({0x00});
        check(!stale_journal.recover(stale_store) &&
                  stale_journal.recovery_required() &&
                  stale_journal.transfer_count() == 0 &&
                  stale_journal.latest_records().empty() &&
                  stale_journal.next_sequence() == 1,
              "failed subsequent recovery clears previously trusted in-memory records");
        stale_store.records.pop_back();
        check(stale_journal.recover(stale_store) &&
                  stale_journal.transfer_count() == 1,
              "journal can recover again after backing store is restored");
        stale_store.readable = false;
        check(!stale_journal.recover(stale_store) &&
                  stale_journal.recovery_required() &&
                  stale_journal.recovery_issue() ==
                      RegionHandoffJournalRecoveryIssue::StoreReadFailed &&
                  stale_journal.transfer_count() == 0 &&
                  stale_journal.latest_records().empty() &&
                  stale_journal.next_sequence() == 1,
              "store read failure also clears previously trusted in-memory records");
    }

    EntityRegistry registry;
    const auto a = registry.create(EntityType::Player, {3}, {7}, {1.25, 2.5, 3.75});
    const auto b = registry.create(EntityType::Vehicle, {3}, {7}, {-4, 5, 6});
    const auto outside = registry.create(EntityType::Actor, {3}, {8}, {0, 0, 0});
    check(registry.update(a, {9, 8, 7}, {1, 2, 3}), "update source entity");
    const auto exported = registry.snapshot_region({7});
    check(exported.size() == 2 && exported[0].id.value < exported[1].id.value,
          "region snapshot is filtered and deterministic");

    RegionStateTransferLimits limits;
    limits.max_entities = 8;
    limits.max_payload_bytes = 4096;
    limits.max_chunks = 128;
    limits.max_chunk_bytes = 64;
    limits.timeout = std::chrono::milliseconds(100);
    auto captured = capture_region_state(registry, {7}, {10}, 4, 12, limits);
    check(captured && captured->entities.size() == exported.size(), "capture validated region snapshot");
    if (!captured) return 1;
    auto snapshot = *captured;
    auto package = make_region_state_transfer(snapshot, {20}, limits);
    check(package.has_value(), "encode bounded transfer package");
    if (!package) return 1;
    check(package->chunks.size() > 1, "payload split into multiple chunks");

    RegionStateTransferReceiver receiver({20}, {10}, 4, limits);
    auto wrong = package->manifest;
    wrong.target = {21};
    check(!receiver.begin(wrong, now), "reject wrong target");
    wrong = package->manifest;
    wrong.source_epoch = 3;
    check(!receiver.begin(wrong, now), "reject stale source epoch");
    check(receiver.begin(package->manifest, now), "begin valid transfer");

    const auto first = std::span<const std::uint8_t>(package->chunks[0]);
    check(receiver.accept_chunk(0, first, now) == RegionTransferChunkStatus::Accepted,
          "accept first chunk");
    check(receiver.accept_chunk(0, first, now) == RegionTransferChunkStatus::Duplicate,
          "identical duplicate is idempotent");
    bool activated = false;
    check(!receiver.activate([&](const RegionStateSnapshot&) { activated = true; return true; }, now),
          "incomplete transfer cannot activate");
    check(!activated, "activation callback not called for incomplete state");

    for (std::size_t i = package->chunks.size(); i-- > 1;) {
        const auto status = receiver.accept_chunk(i, package->chunks[i], now);
        check(status == (i == 1 ? RegionTransferChunkStatus::Complete :
                                  RegionTransferChunkStatus::Accepted),
              "accept remaining chunks out of order");
    }
    check(receiver.activate([](const RegionStateSnapshot& received) {
        return received.region == RegionID{7} && received.source == ServerID{10} &&
               received.source_epoch == 4 && received.sequence == 12 &&
               received.entities.size() == 2 &&
               received.entities[0].id.value < received.entities[1].id.value;
    }, now), "activate complete validated snapshot");
    check(receiver.last_activated_sequence() == 12 && !receiver.active(),
          "activation advances sequence exactly once");

    check(!receiver.begin(package->manifest, now), "reject replayed transfer sequence");
    auto next_snapshot = snapshot;
    next_snapshot.sequence = 13;
    auto next_package = make_region_state_transfer(next_snapshot, {20}, limits);
    check(next_package && receiver.begin(next_package->manifest, now),
          "accept strictly newer transfer sequence");
    auto corrupted = next_package->chunks[0];
    corrupted[0] ^= 0xff;
    check(receiver.accept_chunk(0, corrupted, now) == RegionTransferChunkStatus::Accepted,
          "accept first chunk for conflict test");
    check(receiver.accept_chunk(0, next_package->chunks[0], now) ==
              RegionTransferChunkStatus::ConflictingDuplicate,
          "conflicting duplicate aborts staged transfer");
    check(!receiver.active(), "conflicting transfer discarded");

    check(receiver.begin(next_package->manifest, now), "restart after rejected transfer");
    for (std::size_t i = 0; i < next_package->chunks.size(); ++i)
        receiver.accept_chunk(i, next_package->chunks[i], now);
    check(!receiver.activate([](const RegionStateSnapshot&) { return false; }, now),
          "failed host activation does not advance sequence");
    check(receiver.active() && receiver.last_activated_sequence() == 12,
          "failed activation remains staged for retry");
    check(receiver.activate([](const RegionStateSnapshot& state) {
        return state.sequence == 13 && state.entities.size() == 2;
    }, now), "retry activation succeeds");

    auto bad_snapshot = snapshot;
    bad_snapshot.sequence = 14;
    bad_snapshot.entities[0].state.position.x = std::numeric_limits<double>::quiet_NaN();
    check(!make_region_state_transfer(bad_snapshot, {20}, limits),
          "reject non-finite entity transform");
    bad_snapshot = snapshot;
    bad_snapshot.sequence = 14;
    bad_snapshot.entities.push_back(bad_snapshot.entities.front());
    check(!make_region_state_transfer(bad_snapshot, {20}, limits),
          "reject duplicate entity IDs");

    // Simulate process restart after durable payload write but before the
    // coordinator can append SnapshotStaged. Recovery restores bytes only;
    // host inspection/idempotent staging remains an explicit operation.
    MemoryRegionSnapshotStore snapshot_store;
    RegionStateTransferReceiver before_crash({20}, {10}, 4, limits);
    check(before_crash.begin(next_package->manifest, now),
          "begin durable snapshot transfer");
    for (std::size_t i = 0; i < next_package->chunks.size(); ++i)
        before_crash.accept_chunk(i, next_package->chunks[i], now);
    check(before_crash.persist_completed_snapshot(9001, snapshot_store),
          "persist complete snapshot before host staging");
    check(snapshot_store.records.contains(9001),
          "durable snapshot record survives receiver destruction");

    // A transfer ID is immutable across every manifest field, not just
    // sequence/checksum. Conflicting retries must never be treated as idempotent.
    auto conflicting_manifest = next_package->manifest;
    ++conflicting_manifest.source_epoch;
    check(snapshot_store.write(9001, conflicting_manifest,
              snapshot_store.records.at(9001).payload) ==
              RegionStateSnapshotStoreWriteResult::NotWritten,
          "reject transfer ID reuse with a different source epoch");
    conflicting_manifest = next_package->manifest;
    ++conflicting_manifest.entity_count;
    check(snapshot_store.write(9001, conflicting_manifest,
              snapshot_store.records.at(9001).payload) ==
              RegionStateSnapshotStoreWriteResult::NotWritten,
          "reject transfer ID reuse with a different entity count");
    conflicting_manifest = next_package->manifest;
    ++conflicting_manifest.chunk_count;
    check(snapshot_store.write(9001, conflicting_manifest,
              snapshot_store.records.at(9001).payload) ==
              RegionStateSnapshotStoreWriteResult::NotWritten,
          "reject transfer ID reuse with a different chunk count");
    check(snapshot_store.write(9001, next_package->manifest,
              snapshot_store.records.at(9001).payload) ==
              RegionStateSnapshotStoreWriteResult::Durable,
          "accept exact idempotent snapshot retry");

    MemoryRegionSnapshotStore corrupt_store = snapshot_store;
    corrupt_store.records.at(9001).payload.front() ^= 0x80;
    RegionStateTransferReceiver corrupt_restore({20}, {10}, 4, limits);
    check(!corrupt_restore.restore_persisted_snapshot(
              9001, corrupt_store, next_package->manifest, now),
          "reject corrupted durable snapshot bytes during restart restore");

    MemoryRegionSnapshotStore mismatched_store = snapshot_store;
    mismatched_store.records.at(9001).manifest.target = ServerID{21};
    RegionStateTransferReceiver mismatched_restore({20}, {10}, 4, limits);
    check(!mismatched_restore.restore_persisted_snapshot(
              9001, mismatched_store, next_package->manifest, now),
          "reject durable record with mismatched stored manifest");

    RegionStateTransferReceiver after_restart({20}, {10}, 4, limits);
    check(after_restart.restore_persisted_snapshot(
              9001, snapshot_store, next_package->manifest, now),
          "restore validated snapshot after simulated restart");
    bool host_staged = false;
    check(after_restart.active() && after_restart.persisted_transfer_id() == 9001,
          "restored bytes remain staged but are not published");
    check(after_restart.activate([&](const RegionStateSnapshot& restored) {
        host_staged = true;
        return restored.sequence == 13 && restored.entities.size() == 2;
    }, now), "host can explicitly restage restored snapshot");
    check(host_staged, "restaging callback is invoked only by explicit host action");
    check(snapshot_store.records.contains(9001),
          "snapshot remains durable until host journal-aware retention cleanup");

    MemoryRegionSnapshotStore ambiguous_store;
    ambiguous_store.next_result = RegionStateSnapshotStoreWriteResult::Indeterminate;
    RegionStateTransferReceiver ambiguous_receiver({20}, {10}, 4, limits);
    check(ambiguous_receiver.begin(next_package->manifest, now),
          "begin ambiguous persistence test");
    for (std::size_t i = 0; i < next_package->chunks.size(); ++i)
        ambiguous_receiver.accept_chunk(i, next_package->chunks[i], now);
    check(!ambiguous_receiver.persist_completed_snapshot(9002, ambiguous_store) &&
              ambiguous_receiver.storage_indeterminate(),
          "indeterminate durable write quarantines receiver");
    check(!ambiguous_receiver.activate([](const RegionStateSnapshot&) { return true; }, now),
          "quarantined receiver cannot publish snapshot");

    RegionStateTransferReceiver timed({20}, {10}, 4, limits);
    check(timed.begin(next_package->manifest, now), "begin timeout test");
    timed.expire(now + std::chrono::milliseconds(101));
    check(!timed.active() && timed.received_bytes() == 0, "expired transfer releases staged memory");

    // Shared filesystem location for the real-store publication tests below.
    const auto store_dir = std::filesystem::temp_directory_path() /
        ("dwe-region-snapshot-store-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));

    // Competing publishers with different immutable contents must never both win.
    {
        auto conflicting_payload = snapshot_store.records.at(9001).payload;
        conflicting_payload.back() ^= 0x01;
        auto conflicting_manifest = next_package->manifest;
        conflicting_manifest.checksum = region_transfer_detail::checksum(conflicting_payload);
        constexpr std::size_t contender_count = 2;
        std::atomic<std::size_t> ready{0};
        std::atomic<bool> start{false};
        std::array<RegionStateSnapshotStoreWriteResult, contender_count> results{
            RegionStateSnapshotStoreWriteResult::Indeterminate,
            RegionStateSnapshotStoreWriteResult::Indeterminate};
        std::vector<std::thread> writers;
        writers.emplace_back([&] {
            FileRegionStateSnapshotStore store(store_dir, 1024 * 1024);
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            results[0] = store.write(9104, next_package->manifest,
                                     snapshot_store.records.at(9001).payload);
        });
        writers.emplace_back([&] {
            FileRegionStateSnapshotStore store(store_dir, 1024 * 1024);
            ready.fetch_add(1, std::memory_order_release);
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            results[1] = store.write(9104, conflicting_manifest, conflicting_payload);
        });
        while (ready.load(std::memory_order_acquire) != contender_count)
            std::this_thread::yield();
        start.store(true, std::memory_order_release);
        for (auto& writer : writers) writer.join();
        const auto durable_count = static_cast<std::size_t>(std::count(
            results.begin(), results.end(), RegionStateSnapshotStoreWriteResult::Durable));
        const auto rejected_count = static_cast<std::size_t>(std::count(
            results.begin(), results.end(), RegionStateSnapshotStoreWriteResult::NotWritten));
        check(durable_count == 1 && rejected_count == 1,
              "concurrent conflicting publishers have exactly one durable winner");
        FileRegionStateSnapshotStore verify_store(store_dir, 1024 * 1024);
        StoredRegionStateSnapshot winner;
        check(verify_store.read(9104, winner) &&
                  (winner.payload == snapshot_store.records.at(9001).payload ||
                   winner.payload == conflicting_payload),
              "conflicting publication leaves one complete immutable winner");
    }

#ifndef _WIN32
    // Separate OS processes must arbitrate immutable publication through the
    // filesystem's no-replace primitive, not a process-local mutex.
    {
        const auto run_process_race = [&](std::uint64_t transfer_id,
                                          const RegionStateTransferManifest& first_manifest,
                                          const std::vector<std::uint8_t>& first_payload,
                                          const RegionStateTransferManifest& second_manifest,
                                          const std::vector<std::uint8_t>& second_payload) {
            int ready_pipe[2]{-1, -1};
            int start_pipe[2]{-1, -1};
            if (::pipe(ready_pipe) != 0 || ::pipe(start_pipe) != 0) {
                check(false, "create inter-process snapshot publication barriers");
                if (ready_pipe[0] >= 0) ::close(ready_pipe[0]);
                if (ready_pipe[1] >= 0) ::close(ready_pipe[1]);
                if (start_pipe[0] >= 0) ::close(start_pipe[0]);
                if (start_pipe[1] >= 0) ::close(start_pipe[1]);
                return std::array<int, 2>{-1, -1};
            }

            const auto launch = [&](const RegionStateTransferManifest& manifest,
                                    const std::vector<std::uint8_t>& payload) -> pid_t {
                const pid_t child = ::fork();
                if (child != 0) return child;
                ::close(ready_pipe[0]);
                ::close(start_pipe[1]);
                FileRegionStateSnapshotStore child_store(store_dir, 1024 * 1024);
                const char ready = 'R';
                if (::write(ready_pipe[1], &ready, 1) != 1) ::_exit(3);
                char start{};
                ssize_t received;
                do { received = ::read(start_pipe[0], &start, 1); }
                while (received < 0 && errno == EINTR);
                if (received != 1 || start != 'G') ::_exit(3);
                const auto result = child_store.write(transfer_id, manifest, payload);
                ::_exit(result == RegionStateSnapshotStoreWriteResult::Durable ? 0 :
                        result == RegionStateSnapshotStoreWriteResult::NotWritten ? 1 : 2);
            };

            const pid_t first = launch(first_manifest, first_payload);
            const pid_t second = first > 0 ? launch(second_manifest, second_payload) : -1;
            ::close(ready_pipe[1]);
            ::close(start_pipe[0]);
            if (first <= 0 || second <= 0) {
                if (first > 0) { ::kill(first, SIGKILL); int ignored{}; ::waitpid(first, &ignored, 0); }
                if (second > 0) { ::kill(second, SIGKILL); int ignored{}; ::waitpid(second, &ignored, 0); }
                ::close(ready_pipe[0]);
                ::close(start_pipe[1]);
                check(false, "launch independent snapshot writer processes");
                return std::array<int, 2>{-1, -1};
            }

            std::size_t ready_count = 0;
            while (ready_count < 2) {
                pollfd ready_event{ready_pipe[0], POLLIN | POLLHUP, 0};
                const int polled = ::poll(&ready_event, 1, 5000);
                if (polled < 0 && errno == EINTR) continue;
                if (polled <= 0) break;
                char marker{};
                const auto amount = ::read(ready_pipe[0], &marker, 1);
                if (amount < 0 && errno == EINTR) continue;
                if (amount != 1 || marker != 'R') break;
                ++ready_count;
            }
            ::close(ready_pipe[0]);
            const char go[2] = {'G', 'G'};
            const auto released = ready_count == 2 ? ::write(start_pipe[1], go, sizeof(go)) : -1;
            ::close(start_pipe[1]);
            if (ready_count != 2 || released != 2) {
                ::kill(first, SIGKILL);
                ::kill(second, SIGKILL);
                int ignored{};
                ::waitpid(first, &ignored, 0);
                ::waitpid(second, &ignored, 0);
                check(false, "release both snapshot writer processes within the readiness deadline");
                return std::array<int, 2>{-1, -1};
            }

            std::array<int, 2> statuses{-1, -1};
            std::array<pid_t, 2> children{first, second};
            std::array<bool, 2> finished{false, false};
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while ((!finished[0] || !finished[1]) &&
                   std::chrono::steady_clock::now() < deadline) {
                for (std::size_t i = 0; i < children.size(); ++i) {
                    if (finished[i]) continue;
                    int status{};
                    const auto waited = ::waitpid(children[i], &status, WNOHANG);
                    if (waited == children[i]) {
                        finished[i] = true;
                        if (WIFEXITED(status)) statuses[i] = WEXITSTATUS(status);
                    } else if (waited < 0 && errno != EINTR) {
                        finished[i] = true;
                    }
                }
                if (!finished[0] || !finished[1])
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (!finished[0] || !finished[1]) {
                for (std::size_t i = 0; i < children.size(); ++i) {
                    if (!finished[i]) ::kill(children[i], SIGKILL);
                }
                for (std::size_t i = 0; i < children.size(); ++i) {
                    if (!finished[i]) {
                        int ignored{};
                        while (::waitpid(children[i], &ignored, 0) < 0 && errno == EINTR) {}
                    }
                }
                check(false, "snapshot writer processes complete within the publication deadline");
            }
            return statuses;
        };

        const auto& process_payload = snapshot_store.records.at(9001).payload;
        const auto identical_process_results = run_process_race(
            9110, next_package->manifest, process_payload,
            next_package->manifest, process_payload);
        check(identical_process_results[0] == 0 && identical_process_results[1] == 0,
              "separate processes both confirm identical immutable snapshot publication");

        auto process_conflict_payload = process_payload;
        process_conflict_payload.back() ^= 0x01;
        auto process_conflict_manifest = next_package->manifest;
        process_conflict_manifest.checksum =
            region_transfer_detail::checksum(process_conflict_payload);
        const auto conflicting_process_results = run_process_race(
            9111, next_package->manifest, process_payload,
            process_conflict_manifest, process_conflict_payload);
        check((conflicting_process_results[0] == 0 && conflicting_process_results[1] == 1) ||
                  (conflicting_process_results[0] == 1 && conflicting_process_results[1] == 0),
              "separate processes produce exactly one durable winner for conflicting snapshot contents");

        FileRegionStateSnapshotStore process_verify_store(store_dir, 1024 * 1024);
        StoredRegionStateSnapshot process_identical, process_conflict;
        check(process_verify_store.read(9110, process_identical) &&
                  process_identical.payload == process_payload,
              "identical inter-process publication leaves a complete readable record");
        check(process_verify_store.read(9111, process_conflict) &&
                  (process_conflict.payload == process_payload ||
                   process_conflict.payload == process_conflict_payload),
              "conflicting inter-process publication leaves one complete immutable winner");
    }
#endif

    // Exercise the real filesystem adapter and a fresh instance after restart.
    // Independent store instances exercise cross-instance publication races.
    // Every contender writes the exact same immutable transfer record.
    {
        constexpr std::size_t contender_count = 8;
        std::vector<RegionStateSnapshotStoreWriteResult> results(
            contender_count, RegionStateSnapshotStoreWriteResult::Indeterminate);
        std::vector<std::thread> writers;
        writers.reserve(contender_count);
        const auto& durable_payload = snapshot_store.records.at(9001).payload;
        for (std::size_t i = 0; i < contender_count; ++i) {
            writers.emplace_back([&, i] {
                FileRegionStateSnapshotStore independent_store(store_dir, 1024 * 1024);
                results[i] = independent_store.write(9101, next_package->manifest,
                                                       durable_payload);
            });
        }
        for (auto& writer : writers) writer.join();
        for (const auto result : results) {
            if (result != RegionStateSnapshotStoreWriteResult::Durable)
                std::cerr << "Concurrent snapshot writer returned status "
                          << static_cast<int>(result) << '\n';
            check(result == RegionStateSnapshotStoreWriteResult::Durable,
                  "concurrent identical publication is durable for every writer");
        }
    }
    {
        FileRegionStateSnapshotStore file_store(store_dir, 1024 * 1024);
        const auto& durable_payload = snapshot_store.records.at(9001).payload;
        check(file_store.write(9100, next_package->manifest, durable_payload) ==
                  RegionStateSnapshotStoreWriteResult::Durable,
              "file store durably writes a complete snapshot record");
        check(file_store.write(9100, next_package->manifest, durable_payload) ==
                  RegionStateSnapshotStoreWriteResult::Durable,
              "file store accepts exact idempotent retry");
        auto conflict = next_package->manifest;
        ++conflict.source_epoch;
        check(file_store.write(9100, conflict, durable_payload) ==
                  RegionStateSnapshotStoreWriteResult::NotWritten,
              "file store rejects conflicting transfer ID reuse");
    }
    {
        FileRegionStateSnapshotStore reopened_store(store_dir, 1024 * 1024);
        StoredRegionStateSnapshot concurrent_reopened;
        check(reopened_store.read(9101, concurrent_reopened) &&
                  concurrent_reopened.payload == snapshot_store.records.at(9001).payload,
              "concurrently published record is readable after restart");
        StoredRegionStateSnapshot reopened;
        check(reopened_store.read(9100, reopened) &&
                  reopened.manifest.sequence == next_package->manifest.sequence &&
                  reopened.payload == snapshot_store.records.at(9001).payload,
              "new store instance reads durable snapshot after restart");
        RegionStateTransferReceiver file_restore({20}, {10}, 4, limits);
        check(file_restore.restore_persisted_snapshot(
                  9100, reopened_store, next_package->manifest, now),
              "receiver restores snapshot from filesystem adapter");
        const auto record_path = store_dir / "9100.dwss";
        {
            std::fstream corrupt_file(record_path, std::ios::binary | std::ios::in | std::ios::out);
            corrupt_file.seekg(-1, std::ios::end);
            char byte{};
            corrupt_file.read(&byte, 1);
            byte ^= static_cast<char>(0x5a);
            corrupt_file.seekp(-1, std::ios::end);
            corrupt_file.write(&byte, 1);
        }
        StoredRegionStateSnapshot damaged;
        check(!reopened_store.read(9100, damaged),
              "file store rejects damaged record checksum");

        {
            std::ofstream stale(store_dir / "9200.123.1.tmp", std::ios::binary);
            stale << "interrupted write";
        }
        check(reopened_store.write(9200, next_package->manifest,
                                   snapshot_store.records.at(9001).payload) ==
                  RegionStateSnapshotStoreWriteResult::Durable,
              "stale temporary file does not block a fresh immutable snapshot publication");
        check(std::filesystem::exists(store_dir / "9200.123.1.tmp"),
              "snapshot publication leaves unrelated stale temporary files for reconciliation");
        {
            using region_snapshot_store_detail::TemporaryCreateAttempt;
            int attempts = 0;
            const bool retried = region_snapshot_store_detail::create_temporary_with_collision_retry([&] {
                ++attempts;
                return attempts == 1 ? TemporaryCreateAttempt::Collision
                                    : TemporaryCreateAttempt::Created;
            });
            check(retried && attempts == 2,
                  "snapshot temporary creation retries a collision and accepts the next unique name");

            attempts = 0;
            const bool stopped_on_error = region_snapshot_store_detail::create_temporary_with_collision_retry([&] {
                ++attempts;
                return TemporaryCreateAttempt::Failed;
            });
            check(!stopped_on_error && attempts == 1,
                  "snapshot temporary creation does not retry non-collision errors");

            attempts = 0;
            const bool bounded = region_snapshot_store_detail::create_temporary_with_collision_retry([&] {
                ++attempts;
                return TemporaryCreateAttempt::Collision;
            });
            check(!bounded && attempts == 64,
                  "snapshot temporary creation stops after the bounded collision retry limit");
        }
        {
            std::ofstream unrelated(store_dir / "operator-notes.txt", std::ios::binary);
            unrelated << "leave untouched";
        }
        {
            const auto directory_record_path = store_dir / "9208.dwss";
            std::error_code directory_record_error;
            std::filesystem::create_directory(directory_record_path, directory_record_error);
            check(!directory_record_error, "create directory at immutable snapshot filename");
            if (!directory_record_error) {
                StoredRegionStateSnapshot directory_snapshot;
                check(!reopened_store.read(9208, directory_snapshot),
                      "snapshot reader rejects a directory at an immutable record path");
                std::filesystem::remove(directory_record_path, directory_record_error);
                check(!directory_record_error, "remove non-regular snapshot fixture");
            }

            const auto malformed_path = store_dir / "9201.dwss";
            const std::string malformed_bytes = "partial record";
            {
                std::ofstream malformed(malformed_path, std::ios::binary);
                malformed << malformed_bytes;
            }
            check(reopened_store.write(9201, next_package->manifest,
                                       snapshot_store.records.at(9001).payload) ==
                      RegionStateSnapshotStoreWriteResult::Indeterminate,
                  "refuse to overwrite an existing unreadable immutable snapshot");
            std::ifstream preserved(malformed_path, std::ios::binary);
            const std::string preserved_bytes((std::istreambuf_iterator<char>(preserved)),
                                              std::istreambuf_iterator<char>());
            check(preserved_bytes == malformed_bytes,
                  "failed snapshot publication preserves existing unreadable destination bytes");
#ifndef _WIN32
            const auto symlink_path = store_dir / "9207.dwss";
            std::error_code symlink_error;
            std::filesystem::create_symlink(store_dir / "9200.dwss", symlink_path, symlink_error);
            if (!symlink_error) {
                StoredRegionStateSnapshot symlink_snapshot;
                check(!reopened_store.read(9207, symlink_snapshot),
                      "snapshot reader refuses a symlink at an immutable record path");
                check(reopened_store.write(9207, next_package->manifest,
                                           snapshot_store.records.at(9001).payload) ==
                          RegionStateSnapshotStoreWriteResult::Indeterminate,
                      "snapshot writer does not adopt or replace a symlink destination");
                StoredRegionStateSnapshot target_snapshot;
                check(reopened_store.read(9200, target_snapshot),
                      "snapshot symlink rejection leaves the referenced record readable");
                std::filesystem::remove(symlink_path);
            } else {
                check(false, "create symlink fixture for snapshot no-follow validation");
            }
#endif
            const auto hardlink_alias = store_dir / "9200-alias.bin";
            std::error_code hardlink_error;
            std::filesystem::create_hard_link(store_dir / "9200.dwss", hardlink_alias,
                                              hardlink_error);
            if (!hardlink_error) {
                StoredRegionStateSnapshot hardlinked_snapshot;
                check(!reopened_store.read(9200, hardlinked_snapshot),
                      "snapshot reader rejects an immutable record with an external hard link");
                check(reopened_store.write(9200, next_package->manifest,
                                           snapshot_store.records.at(9001).payload) ==
                          RegionStateSnapshotStoreWriteResult::Indeterminate,
                      "snapshot writer refuses to adopt a hard-linked immutable destination");
                std::filesystem::remove(hardlink_alias, hardlink_error);
                check(!hardlink_error && reopened_store.read(9200, hardlinked_snapshot),
                      "snapshot record becomes readable again after removing the external hard link");
            } else {
                check(false, "create hard-link fixture for immutable snapshot isolation");
            }
            const auto valid_path = store_dir / "9200.dwss";
            std::ifstream valid_file(valid_path, std::ios::binary);
            const std::vector<std::uint8_t> valid_bytes(
                (std::istreambuf_iterator<char>(valid_file)), std::istreambuf_iterator<char>());
            check(valid_bytes.size() >= 97, "read valid snapshot fixture for empty-payload validation");
            if (valid_bytes.size() >= 97) {
                std::vector<std::uint8_t> empty_payload_record(valid_bytes.begin(),
                                                               valid_bytes.begin() + 88);
                for (std::size_t i = 72; i < 80; ++i) empty_payload_record[i] = 0;
                const auto record_checksum = region_transfer_detail::checksum(empty_payload_record);
                for (int shift = 56; shift >= 0; shift -= 8)
                    empty_payload_record.push_back(
                        static_cast<std::uint8_t>(record_checksum >> shift));
                const auto empty_path = store_dir / "9202.dwss";
                {
                    std::ofstream empty_file(empty_path, std::ios::binary);
                    empty_file.write(reinterpret_cast<const char*>(empty_payload_record.data()),
                                     static_cast<std::streamsize>(empty_payload_record.size()));
                }
                StoredRegionStateSnapshot empty_snapshot;
                check(!reopened_store.read(9202, empty_snapshot),
                      "snapshot reader rejects a checksum-valid record with an empty payload");
                check(reopened_store.write(9202, next_package->manifest,
                                           snapshot_store.records.at(9001).payload) ==
                          RegionStateSnapshotStoreWriteResult::Indeterminate,
                      "snapshot writer does not adopt an empty-payload immutable destination");

                auto invalid_manifest_bytes = valid_bytes;
                for (std::size_t i = 40; i < 48; ++i) invalid_manifest_bytes[i] = 0;
                const auto invalid_manifest_checksum = region_transfer_detail::checksum(
                    std::span<const std::uint8_t>(invalid_manifest_bytes).first(
                        invalid_manifest_bytes.size() - 8));
                for (int shift = 56; shift >= 0; shift -= 8)
                    invalid_manifest_bytes[invalid_manifest_bytes.size() - 8 +
                        static_cast<std::size_t>((56 - shift) / 8)] =
                            static_cast<std::uint8_t>(invalid_manifest_checksum >> shift);
                const auto invalid_manifest_path = store_dir / "9203.dwss";
                {
                    std::ofstream invalid_file(invalid_manifest_path, std::ios::binary);
                    invalid_file.write(reinterpret_cast<const char*>(invalid_manifest_bytes.data()),
                                       static_cast<std::streamsize>(invalid_manifest_bytes.size()));
                }
                StoredRegionStateSnapshot invalid_manifest_snapshot;
                check(!reopened_store.read(9203, invalid_manifest_snapshot),
                      "snapshot reader rejects checksum-valid records with zero source epoch");

                auto invalid_manifest = next_package->manifest;
                invalid_manifest.source_epoch = 0;
                check(reopened_store.write(9204, invalid_manifest,
                                           snapshot_store.records.at(9001).payload) ==
                          RegionStateSnapshotStoreWriteResult::NotWritten,
                      "snapshot writer rejects manifests with zero source epoch");

                auto mismatched_entity_count_bytes = valid_bytes;
                for (std::size_t i = 56; i < 64; ++i) mismatched_entity_count_bytes[i] = 0;
                mismatched_entity_count_bytes[63] = 2;
                const auto mismatched_entity_checksum = region_transfer_detail::checksum(
                    std::span<const std::uint8_t>(mismatched_entity_count_bytes).first(
                        mismatched_entity_count_bytes.size() - 8));
                for (int shift = 56; shift >= 0; shift -= 8)
                    mismatched_entity_count_bytes[mismatched_entity_count_bytes.size() - 8 +
                        static_cast<std::size_t>((56 - shift) / 8)] =
                            static_cast<std::uint8_t>(mismatched_entity_checksum >> shift);
                const auto mismatched_entity_path = store_dir / "9205.dwss";
                {
                    std::ofstream mismatched_file(mismatched_entity_path, std::ios::binary);
                    mismatched_file.write(
                        reinterpret_cast<const char*>(mismatched_entity_count_bytes.data()),
                        static_cast<std::streamsize>(mismatched_entity_count_bytes.size()));
                }
                StoredRegionStateSnapshot mismatched_entity_snapshot;
                check(!reopened_store.read(9205, mismatched_entity_snapshot),
                      "snapshot reader rejects checksum-valid manifest entity-count mismatch");

                auto mismatched_entity_manifest = next_package->manifest;
                ++mismatched_entity_manifest.entity_count;
                check(reopened_store.write(9206, mismatched_entity_manifest,
                                           snapshot_store.records.at(9001).payload) ==
                          RegionStateSnapshotStoreWriteResult::NotWritten,
                      "snapshot writer rejects manifest entity-count mismatch");
            }
        }
        check(std::filesystem::create_directory(store_dir / "nested-directory"),
              "create non-regular snapshot inventory entry");
        check(std::filesystem::copy_file(store_dir / "9101.dwss",
                  store_dir / "00009101.dwss"),
              "create non-canonical alias for a valid snapshot");
#ifndef _WIN32
        std::error_code symlink_error;
        std::filesystem::create_symlink(store_dir / "9101.dwss",
                                        store_dir / "9102.dwss", symlink_error);
        check(!symlink_error, "create symlink alias for a valid snapshot");
        if (!symlink_error) {
            StoredRegionStateSnapshot symlinked;
            check(!reopened_store.read(9102, symlinked),
                  "snapshot reads reject symbolic-link records");
            check(reopened_store.write(9102, next_package->manifest, snapshot_store.records.at(9001).payload) ==
                      RegionStateSnapshotStoreWriteResult::Indeterminate,
                  "snapshot writes never treat a symbolic-link target as a durable record");
        }
        const auto fifo_path = store_dir / "9103.dwss";
        const bool fifo_created = ::mkfifo(fifo_path.c_str(), 0600) == 0;
        check(fifo_created, "create FIFO snapshot entry");
        if (fifo_created) {
            StoredRegionStateSnapshot fifo_record;
            check(!reopened_store.read(9103, fifo_record),
                  "snapshot reads reject FIFO entries without blocking");
            check(reopened_store.write(9103, next_package->manifest,
                                       snapshot_store.records.at(9001).payload) ==
                      RegionStateSnapshotStoreWriteResult::Indeterminate,
                  "snapshot writes do not adopt FIFO entries as durable records");
        }
#endif
        const auto inventory = reopened_store.scan_files();
        FileRegionStateSnapshotStore bounded_inventory_store(store_dir,
            64u * 1024u * 1024u, 2);
        const auto bounded_inspection = bounded_inventory_store.inspect();
        check(bounded_inspection.health == RegionSnapshotStoreHealth::Unreadable &&
                  bounded_inspection.error == std::make_error_code(std::errc::file_too_large),
              "snapshot inventory fails closed when configured entry limit is exceeded");
        const auto has_entry = [&](const std::string& filename,
                                   RegionSnapshotStoreFileKind kind,
                                   bool verified) {
            for (const auto& entry : inventory)
                if (entry.filename == filename && entry.kind == kind &&
                    entry.verified_snapshot == verified) return true;
            return false;
        };
        check(has_entry("9101.dwss", RegionSnapshotStoreFileKind::Snapshot, true),
              "diagnostic scan verifies complete immutable snapshot");
        check(has_entry("00009101.dwss", RegionSnapshotStoreFileKind::Snapshot, false),
              "diagnostic scan does not verify a non-canonical alias via the canonical file");
        check(has_entry("9100.dwss", RegionSnapshotStoreFileKind::Snapshot, false),
              "diagnostic scan reports checksum-damaged final record");
        check(has_entry("9201.dwss", RegionSnapshotStoreFileKind::Snapshot, false),
              "diagnostic scan reports incomplete final record");
        check(has_entry("9200.123.1.tmp", RegionSnapshotStoreFileKind::Temporary, false),
              "diagnostic scan inventories interrupted temporary files");
        check(has_entry("operator-notes.txt", RegionSnapshotStoreFileKind::Other, false),
              "diagnostic scan leaves unrelated files identifiable");
        check(has_entry("nested-directory", RegionSnapshotStoreFileKind::Other, false),
              "diagnostic scan records non-regular entries and continues");
#ifndef _WIN32
        if (!symlink_error)
            check(has_entry("9102.dwss", RegionSnapshotStoreFileKind::Other, false),
                  "diagnostic scan classifies symbolic-link records as non-regular");
        if (fifo_created) {
            const auto fifo_entry = std::find_if(inventory.begin(), inventory.end(),
                [](const auto& entry) { return entry.filename == "9103.dwss"; });
            check(fifo_entry != inventory.end() && !fifo_entry->regular_file &&
                      fifo_entry->kind == RegionSnapshotStoreFileKind::Other,
                  "diagnostic scan classifies FIFO records as non-regular");
        }
#endif
    }
#ifndef _WIN32
    // Snapshot I/O and inventory stay attached to the directory descriptor even
    // if the configured pathname is renamed and replaced after construction.
    const auto pinned_snapshot_parent = std::filesystem::temp_directory_path() /
        ("dwe-region-snapshot-pinned-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto pinned_snapshot_dir = pinned_snapshot_parent / "store";
    const auto moved_snapshot_dir = pinned_snapshot_parent / "moved";
    {
        FileRegionStateSnapshotStore pinned_store(pinned_snapshot_dir, 1024 * 1024);
        const auto& durable_payload = snapshot_store.records.at(9001).payload;
        check(pinned_store.write(9200, next_package->manifest, durable_payload) ==
                  RegionStateSnapshotStoreWriteResult::Durable,
              "write initial snapshot before directory rename");
        std::filesystem::rename(pinned_snapshot_dir, moved_snapshot_dir);
        std::filesystem::create_directory(pinned_snapshot_dir);
        StoredRegionStateSnapshot pinned_read;
        check(pinned_store.read(9200, pinned_read) &&
                  pinned_read.payload == durable_payload,
              "read snapshot through pinned directory after pathname replacement");
        check(pinned_store.write(9201, next_package->manifest, durable_payload) ==
                  RegionStateSnapshotStoreWriteResult::Durable,
              "publish snapshot through pinned directory after pathname replacement");
        const auto inventory = pinned_store.scan_files();
        check(std::any_of(inventory.begin(), inventory.end(), [](const auto& entry) {
                  return entry.filename == "9200.dwss" && entry.verified_snapshot;
              }) &&
              std::any_of(inventory.begin(), inventory.end(), [](const auto& entry) {
                  return entry.filename == "9201.dwss" && entry.verified_snapshot;
              }),
              "scan inventory through pinned directory after pathname replacement");
    }
    check(std::filesystem::exists(moved_snapshot_dir / "9200.dwss") &&
          std::filesystem::exists(moved_snapshot_dir / "9201.dwss") &&
          !std::filesystem::exists(pinned_snapshot_dir / "9200.dwss") &&
          !std::filesystem::exists(pinned_snapshot_dir / "9201.dwss"),
          "snapshot writes remain in renamed original directory");
    std::error_code pinned_snapshot_cleanup_error;
    std::filesystem::remove_all(pinned_snapshot_parent, pinned_snapshot_cleanup_error);
    check(!pinned_snapshot_cleanup_error, "remove pinned snapshot directory fixture");
#endif
#ifndef _WIN32
    // A detached pinned snapshot directory must not accept new records or
    // masquerade as an empty readable store.
    const auto unlinked_snapshot_root = std::filesystem::temp_directory_path() /
        ("dwe-region-snapshot-unlinked-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto unlinked_snapshot_dir = unlinked_snapshot_root / "store";
    std::filesystem::create_directories(unlinked_snapshot_dir);
    {
        FileRegionStateSnapshotStore unlinked_store(unlinked_snapshot_dir, 1024 * 1024);
        const auto& unlinked_payload = snapshot_store.records.at(9001).payload;
        std::error_code remove_unlinked_error;
        std::filesystem::remove(unlinked_snapshot_dir, remove_unlinked_error);
        check(!remove_unlinked_error, "unlink empty pinned snapshot directory fixture");
        check(unlinked_store.write(9202, next_package->manifest, unlinked_payload) ==
                  RegionStateSnapshotStoreWriteResult::NotWritten,
              "refuse snapshot publication into unlinked parent directory");
        StoredRegionStateSnapshot unlinked_out;
        check(!unlinked_store.read(9202, unlinked_out),
              "refuse snapshot read from unlinked parent directory");
        const auto unlinked_health = unlinked_store.inspect();
        check(unlinked_health.health == RegionSnapshotStoreHealth::Unreadable &&
                  static_cast<bool>(unlinked_health.error),
              "report unlinked snapshot directory as unreadable");
    }
    std::error_code cleanup_unlinked_root_error;
    std::filesystem::remove_all(unlinked_snapshot_root, cleanup_unlinked_root_error);
    check(!cleanup_unlinked_root_error, "remove unlinked snapshot directory fixture");
#endif
    std::error_code cleanup_error;
    std::filesystem::remove_all(store_dir, cleanup_error);
    check(!cleanup_error, "filesystem store test directory cleanup");


    // Startup inspection is deliberately non-destructive and distinguishes a
    // verified store from residue/unknown files and an unreadable directory.
    const auto health_dir = std::filesystem::temp_directory_path() /
        ("dwe-region-snapshot-health-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        FileRegionStateSnapshotStore healthy_store(health_dir, 1024 * 1024);
        const auto& health_payload = snapshot_store.records.at(9001).payload;
        check(healthy_store.write(9300, next_package->manifest, health_payload) ==
                  RegionStateSnapshotStoreWriteResult::Durable,
              "write fixture for clean startup inspection");
        const auto healthy = healthy_store.inspect();
        check(healthy.health == RegionSnapshotStoreHealth::Healthy &&
                  healthy.files.size() == 1 && !healthy.error,
              "startup inspection accepts a directory containing only verified snapshots");

        {
            std::ofstream unknown(health_dir / "unexpected.bin", std::ios::binary);
            unknown << "unclassified data";
        }
        const auto needs_reconciliation = healthy_store.inspect();
        check(needs_reconciliation.health == RegionSnapshotStoreHealth::NeedsReconciliation &&
                  needs_reconciliation.files.size() == 2,
              "startup inspection flags unknown files without deleting them");
        check(std::filesystem::exists(health_dir / "unexpected.bin"),
              "startup inspection preserves unknown files");

        std::error_code remove_error;
        std::filesystem::remove_all(health_dir, remove_error);
        check(!remove_error, "remove startup inspection fixture directory");
        const auto unreadable = healthy_store.inspect();
        check(unreadable.health == RegionSnapshotStoreHealth::Unreadable &&
                  static_cast<bool>(unreadable.error),
              "startup inspection reports directory I/O failure as unreadable");
    }

    // Read-only journal/snapshot reconciliation reports both directions of
    // inconsistency and never mutates the snapshot store.
    {
        MemoryHandoffJournalStore journal_store;
        RegionHandoffJournal journal;
        RegionHandoffJournalRecord begun;
        begun.transfer_id = 9400;
        begun.region = next_package->manifest.region;
        begun.source = next_package->manifest.source;
        begun.target = next_package->manifest.target;
        begun.source_epoch = next_package->manifest.source_epoch;
        check(journal.append(journal_store, begun), "seed reconciliation journal begin");
        auto staged = begun;
        staged.event = RegionHandoffJournalEvent::SnapshotStaged;
        staged.snapshot_sequence = next_package->manifest.sequence;
        check(journal.append(journal_store, staged), "seed reconciliation snapshot milestone");

        MemoryRegionSnapshotStore reconciliation_store;
        const auto& manifest = next_package->manifest;
        const auto& payload = snapshot_store.records.at(9001).payload;
        check(reconciliation_store.write(9400, manifest, payload) ==
                  RegionStateSnapshotStoreWriteResult::Durable,
              "seed matching durable snapshot");
        RegionSnapshotStoreInspection inventory;
        inventory.health = RegionSnapshotStoreHealth::Healthy;
        inventory.files.push_back({"9400.dwss", RegionSnapshotStoreFileKind::Snapshot,
                                   9400, payload.size() + 96, true, true});
        auto report = reconcile_region_snapshots_read_only(inventory, journal, reconciliation_store);
        check(report.consistent(), "matching journal milestone and snapshot reconcile cleanly");

        // Combine snapshot evidence with the authoritative lease and local route.
        // The helper must report the pre-fence state for host review without
        // changing either source of truth or publishing a route.
        RegionAuthority startup_authority;
        WorldRegionDirectory startup_directory;
        check(startup_directory.register_server({10}), "register startup source");
        check(startup_directory.register_server({20}), "register startup target");
        check(startup_authority.assign({7}, {20}), "seed startup lease epoch one");
        check(startup_authority.transfer({7}, {20}, 1, {10}), "advance startup lease epoch two");
        check(startup_authority.transfer({7}, {10}, 2, {20}), "advance startup lease epoch three");
        check(startup_authority.transfer({7}, {20}, 3, {10}), "seed startup source lease epoch four");
        check(startup_directory.reconcile_authority({7}, {10}, 4),
              "seed startup route from authoritative lease");
        check(startup_directory.begin_migration({7}, {10}, {20}, 4),
              "seed startup migrating route");
        const auto startup = assess_region_handoff_startup_read_only(
            inventory, journal, reconciliation_store, startup_authority, startup_directory);
        check(startup.snapshot_reconciliation.consistent() && startup.transfers.size() == 1 &&
                  startup.transfers.front().snapshot_evidence_consistent,
              "combined startup assessment accepts matching snapshot evidence");
        check(startup.transfers.front().disposition ==
                  RegionHandoffRecoveryDisposition::PreFenceNeedsHostDecision &&
                  startup.requires_host_inspection() && !startup.consistent(),
              "combined startup assessment keeps pre-fence transfer for host decision");

        // A leading-zero filename is parsed as the same numeric transfer ID as
        // its canonical filename. Do not select either inventory entry as the
        // authoritative snapshot when two paths claim one transfer identity.
        auto duplicate_inventory = inventory;
        duplicate_inventory.files.push_back({
            "00009400.dwss", RegionSnapshotStoreFileKind::Snapshot,
            9400, payload.size() + 96, true, true});
        auto stress_inventory = inventory;
        constexpr std::uint64_t stress_snapshot_count = 2048;
        stress_inventory.files.reserve(stress_snapshot_count);
        for (std::uint64_t id = 1; id <= stress_snapshot_count; ++id) {
            stress_inventory.files.push_back({
                std::to_string(100000 + id) + ".dwss",
                RegionSnapshotStoreFileKind::Snapshot, 100000 + id,
                payload.size() + 96, true, true});
        }
        const auto stress_report = reconcile_region_snapshots_read_only(
            stress_inventory, journal, reconciliation_store);
        check(stress_report.findings.size() == stress_snapshot_count,
              "snapshot reconciliation handles large orphan inventories without quadratic lookup");

        const auto duplicate_report = reconcile_region_snapshots_read_only(
            duplicate_inventory, journal, reconciliation_store);
        check(!duplicate_report.consistent() && duplicate_report.findings.size() == 1 &&
                  duplicate_report.findings.front().issue ==
                      RegionSnapshotReconciliationIssue::StoreEntryNeedsReview &&
                  duplicate_report.findings.front().transfer_id == 9400 &&
                  duplicate_report.findings.front().filename == "9400.dwss",
              "reject duplicate snapshot inventory identity without selecting a file");
        const auto duplicate_startup = assess_region_handoff_startup_read_only(
            duplicate_inventory, journal, reconciliation_store,
            startup_authority, startup_directory);
        check(duplicate_startup.transfers.size() == 1 &&
                  !duplicate_startup.transfers.front().snapshot_evidence_consistent &&
                  duplicate_startup.transfers.front().requires_host_inspection() &&
                  duplicate_startup.requires_host_inspection(),
              "duplicate snapshot identity blocks clean startup evidence for its transfer");
        // A failed journal recovery must remain visible in the aggregate startup
        // report even when no transfer records were accepted into memory.
        MemoryHandoffJournalStore damaged_startup_store;
        RegionHandoffJournalRecord damaged_begin;
        damaged_begin.transfer_id = 9450;
        damaged_begin.region = {7};
        damaged_begin.source = {10};
        damaged_begin.target = {20};
        damaged_begin.source_epoch = 4;
        RegionHandoffJournal damaged_seed;
        check(damaged_seed.append(damaged_startup_store, damaged_begin),
              "seed journal record for startup integrity diagnostic");
        damaged_startup_store.records.front().back() ^= 0x01;
        RegionHandoffJournal damaged_startup_journal;
        check(!damaged_startup_journal.recover(damaged_startup_store) &&
                  damaged_startup_journal.recovery_issue() ==
                      RegionHandoffJournalRecoveryIssue::CorruptRecord,
              "recover damaged startup journal into fail-closed diagnostic state");
        const auto damaged_startup = assess_region_handoff_startup_read_only(
            inventory, damaged_startup_journal, reconciliation_store,
            startup_authority, startup_directory);
        check(damaged_startup.journal_recovery_required &&
                  damaged_startup.journal_recovery_issue ==
                      RegionHandoffJournalRecoveryIssue::CorruptRecord &&
                  damaged_startup.journal_failed_record_index == 1 &&
                  damaged_startup.requires_host_inspection() &&
                  !damaged_startup.consistent(),
              "aggregate startup assessment exposes journal integrity failure");

        // Lease and local route are separate observations. A newer target-owned
        // route must not be silently treated as matching the still source-owned lease.
        WorldRegionDirectory divergent_directory;
        check(divergent_directory.register_server({10}), "register divergent source");
        check(divergent_directory.register_server({20}), "register divergent target");
        check(divergent_directory.reconcile_authority({7}, {20}, 5),
              "seed divergent target route at next epoch");
        const auto divergent_startup = assess_region_handoff_startup_read_only(
            inventory, journal, reconciliation_store, startup_authority, divergent_directory);
        check(divergent_startup.transfers.size() == 1 &&
                  divergent_startup.transfers.front().lease_present &&
                  divergent_startup.transfers.front().route_present &&
                  divergent_startup.transfers.front().lease_matches_source &&
                  !divergent_startup.transfers.front().lease_matches_target &&
                  !divergent_startup.transfers.front().route_matches_source &&
                  divergent_startup.transfers.front().route_matches_target &&
                  divergent_startup.transfers.front().lease_route_disagreement &&
                  !divergent_startup.transfers.front().authority_route_consistent() &&
                  divergent_startup.transfers.front().requires_host_inspection() &&
                  divergent_startup.requires_host_inspection(),
              "startup assessment exposes divergent authoritative lease and local route");

        RegionHandoffStartupTransferAssessment unrelated_authority;
        unrelated_authority.lease_present = true;
        unrelated_authority.route_present = true;
        // Mutual agreement is insufficient if both observations are unrelated
        // to the source and target identities recorded in the handoff journal.
        check(!unrelated_authority.authority_route_consistent(),
              "authority and route must match a journaled handoff endpoint");

        const auto startup_lease = startup_authority.lease({7});
        const auto startup_route = startup_directory.lookup({7});
        check(startup_lease && startup_lease->owner == ServerID{10} && startup_lease->epoch == 4 &&
                  startup_route && startup_route->status == RegionRouteStatus::Migrating &&
                  startup_route->owner == ServerID{10} &&
                  reconciliation_store.records.size() == 1,
              "combined startup assessment does not mutate lease route or snapshot store");

        // Multiple unresolved transfers for one region are a cross-transfer
        // conflict even when their individual observations appear plausible.
        MemoryHandoffJournalStore conflict_journal_store;
        RegionHandoffJournal conflict_journal;
        RegionHandoffJournalRecord first_pending;
        first_pending.transfer_id = 9600;
        first_pending.region = {7};
        first_pending.source = {10};
        first_pending.target = {20};
        first_pending.source_epoch = 4;
        check(conflict_journal.append(conflict_journal_store, first_pending),
              "seed first pending transfer for conflict assessment");
        auto second_pending = first_pending;
        second_pending.transfer_id = 9601;
        second_pending.target = {30};
        check(conflict_journal.append(conflict_journal_store, second_pending),
              "seed second pending transfer for same region");
        WorldRegionDirectory conflict_directory;
        check(conflict_directory.register_server({10}), "register conflict source");
        check(conflict_directory.register_server({20}), "register conflict target one");
        check(conflict_directory.register_server({30}), "register conflict target two");
        check(conflict_directory.reconcile_authority({7}, {10}, 4),
              "seed conflict assessment route");
        const auto conflict_assessment = assess_region_handoff_startup_read_only(
            inventory, conflict_journal, reconciliation_store,
            startup_authority, conflict_directory);
        check(conflict_assessment.transfers.size() == 2 &&
                  conflict_assessment.conflicting_regions.size() == 1 &&
                  conflict_assessment.conflicting_regions.front().region == RegionID{7} &&
                  conflict_assessment.conflicting_regions.front().transfer_ids.size() == 2,
              "startup assessment groups multiple unresolved transfers for one region");
        check(conflict_assessment.has_conflicting_transfers() &&
                  conflict_assessment.requires_host_inspection() &&
                  !conflict_assessment.consistent(),
              "cross-transfer region conflict requires host inspection");
        check(conflict_assessment.conflicting_regions.front().target_conflict &&
                  !conflict_assessment.conflicting_regions.front().source_conflict &&
                  !conflict_assessment.conflicting_regions.front().source_epoch_conflict &&
                  conflict_assessment.conflicting_regions.front().expected_source == ServerID{10} &&
                  conflict_assessment.conflicting_regions.front().expected_source_epoch == 4,
              "classify conflicting target expectation separately from source and epoch");
        auto third_pending = first_pending;
        third_pending.transfer_id = 9602;
        third_pending.source = {30};
        third_pending.target = {20};
        third_pending.source_epoch = 5;
        check(conflict_journal.append(conflict_journal_store, third_pending),
              "seed transfer with conflicting source and epoch expectations");
        check(conflict_journal.recover(conflict_journal_store),
              "recover multi-transfer journal for identity conflict assessment");
        const auto identity_conflict_assessment = assess_region_handoff_startup_read_only(
            inventory, conflict_journal, reconciliation_store,
            startup_authority, conflict_directory);
        check(identity_conflict_assessment.conflicting_regions.size() == 1 &&
                  identity_conflict_assessment.conflicting_regions.front().transfer_ids.size() == 3 &&
                  identity_conflict_assessment.conflicting_regions.front().source_conflict &&
                  identity_conflict_assessment.conflicting_regions.front().target_conflict &&
                  identity_conflict_assessment.conflicting_regions.front().source_epoch_conflict,
              "classify source, target and epoch disagreement across unresolved transfers");
        const auto conflict_route = conflict_directory.lookup({7});
        check(conflict_route && conflict_route->owner == ServerID{10} &&
                  conflict_route->epoch == 4 && conflict_route->status == RegionRouteStatus::Active,
              "cross-transfer conflict assessment does not mutate routing");

        inventory.files.push_back({"9500.dwss", RegionSnapshotStoreFileKind::Snapshot,
                                   9500, payload.size() + 96, true, true});
        report = reconcile_region_snapshots_read_only(inventory, journal, reconciliation_store);
        check(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
                  return finding.issue == RegionSnapshotReconciliationIssue::OrphanSnapshot &&
                         finding.transfer_id == 9500;
              }), "report snapshot with no journal record as orphan");

        inventory.files.clear();
        MemoryRegionSnapshotStore missing_store;
        report = reconcile_region_snapshots_read_only(inventory, journal, missing_store);
        check(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
                  return finding.issue == RegionSnapshotReconciliationIssue::JournalSnapshotMissing &&
                         finding.transfer_id == 9400;
              }), "report journal milestone whose snapshot is missing");

        // Restore the observed file before the manifest-mismatch and damaged-file
        // cases; the missing-snapshot case above intentionally used an empty inventory.
        inventory.files.push_back({"9400.dwss", RegionSnapshotStoreFileKind::Snapshot,
                                   9400, payload.size() + 96, true, true});
        auto mismatched_manifest = manifest;
        mismatched_manifest.sequence += 1;
        MemoryRegionSnapshotStore mismatch_store;
        check(mismatch_store.write(9400, mismatched_manifest, payload) ==
                  RegionStateSnapshotStoreWriteResult::Durable,
              "seed mismatched snapshot manifest");
        report = reconcile_region_snapshots_read_only(inventory, journal, mismatch_store);
        check(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
                  return finding.issue == RegionSnapshotReconciliationIssue::SnapshotManifestMismatch;
              }), "report snapshot manifest inconsistent with journal");

        const auto mismatched_snapshot_startup = assess_region_handoff_startup_read_only(
            inventory, journal, mismatch_store, startup_authority, startup_directory);
        check(mismatched_snapshot_startup.transfers.size() == 1 &&
                  !mismatched_snapshot_startup.transfers.front().snapshot_evidence_consistent &&
                  mismatched_snapshot_startup.transfers.front().snapshot_findings.size() == 1 &&
                  mismatched_snapshot_startup.transfers.front().snapshot_findings.front().issue ==
                      RegionSnapshotReconciliationIssue::SnapshotManifestMismatch &&
                  mismatched_snapshot_startup.transfers.front().snapshot_findings.front().transfer_id == 9400 &&
                  mismatched_snapshot_startup.transfers.front().requires_host_inspection() &&
                  mismatched_snapshot_startup.requires_host_inspection(),
              "attribute snapshot manifest mismatch and finding to its startup transfer");


        // Verify every journal-bound manifest identity component independently.
        // A validly stored/checksummed snapshot is still unsafe when it belongs to
        // another region, source, target, or source epoch.
        const auto check_manifest_identity_mismatch = [&](RegionStateTransferManifest candidate,
                                                           const char* message) {
            MemoryRegionSnapshotStore candidate_store;
            check(candidate_store.write(9400, candidate, payload) ==
                      RegionStateSnapshotStoreWriteResult::Durable,
                  "seed independently mismatched but internally valid snapshot manifest");
            const auto candidate_report = reconcile_region_snapshots_read_only(
                inventory, journal, candidate_store);
            check(std::any_of(candidate_report.findings.begin(), candidate_report.findings.end(),
                      [](const auto& finding) {
                          return finding.issue == RegionSnapshotReconciliationIssue::SnapshotManifestMismatch &&
                                 finding.transfer_id == 9400;
                      }), message);
        };
        auto identity_mismatch = manifest;
        identity_mismatch.region = {8};
        check_manifest_identity_mismatch(identity_mismatch,
            "reject snapshot manifest for a different region");
        identity_mismatch = manifest;
        identity_mismatch.source = {11};
        check_manifest_identity_mismatch(identity_mismatch,
            "reject snapshot manifest for a different source server");
        identity_mismatch = manifest;
        identity_mismatch.target = {21};
        check_manifest_identity_mismatch(identity_mismatch,
            "reject snapshot manifest for a different target server");
        identity_mismatch = manifest;
        ++identity_mismatch.source_epoch;
        check_manifest_identity_mismatch(identity_mismatch,
            "reject snapshot manifest for a different source epoch");

        inventory.health = RegionSnapshotStoreHealth::NeedsReconciliation;
        inventory.files[0].verified_snapshot = false;
        report = reconcile_region_snapshots_read_only(inventory, journal, reconciliation_store);
        check(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
                  return finding.issue == RegionSnapshotReconciliationIssue::SnapshotUnreadable &&
                         finding.transfer_id == 9400;
              }) && std::none_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
                  return finding.issue == RegionSnapshotReconciliationIssue::JournalSnapshotMissing;
              }), "classify damaged snapshot once without a false missing-snapshot finding");

        const auto unreadable_snapshot_startup = assess_region_handoff_startup_read_only(
            inventory, journal, reconciliation_store, startup_authority, startup_directory);
        check(unreadable_snapshot_startup.transfers.size() == 1 &&
                  !unreadable_snapshot_startup.transfers.front().snapshot_evidence_consistent &&
                  unreadable_snapshot_startup.transfers.front().snapshot_findings.size() == 1 &&
                  unreadable_snapshot_startup.transfers.front().snapshot_findings.front().issue ==
                      RegionSnapshotReconciliationIssue::SnapshotUnreadable &&
                  unreadable_snapshot_startup.transfers.front().snapshot_findings.front().transfer_id == 9400 &&
                  unreadable_snapshot_startup.transfers.front().requires_host_inspection(),
              "attribute unreadable snapshot finding to its startup transfer");

        inventory.health = RegionSnapshotStoreHealth::Unreadable;
        report = reconcile_region_snapshots_read_only(inventory, journal, reconciliation_store);
        check(!report.consistent() && report.findings.size() == 1 &&
                  report.findings.front().issue == RegionSnapshotReconciliationIssue::StoreUnreadable,
              "unreadable inventory blocks reconciliation conclusions");
        check(reconciliation_store.records.size() == 1,
              "read-only reconciliation leaves durable snapshot records unchanged");
    }

    // A recoverable inventory with one damaged transfer must not taint
    // snapshot evidence for unrelated transfers. Store-wide findings still taint all.
    {
        MemoryHandoffJournalStore scoped_journal_store;
        RegionHandoffJournal scoped_journal;
        const auto make_scoped_record = [](std::uint64_t id) {
            RegionHandoffJournalRecord record;
            record.transfer_id = id;
            record.region = {7};
            record.source = {10};
            record.target = {20};
            record.source_epoch = 4;
            return record;
        };
        auto damaged_transfer = make_scoped_record(9800);
        check(scoped_journal.append(scoped_journal_store, damaged_transfer),
              "seed transfer with damaged snapshot evidence");
        damaged_transfer.event = RegionHandoffJournalEvent::SnapshotStaged;
        damaged_transfer.snapshot_sequence = next_package->manifest.sequence;
        check(scoped_journal.append(scoped_journal_store, damaged_transfer),
              "record damaged transfer snapshot milestone");

        auto healthy_transfer = make_scoped_record(9801);
        healthy_transfer.region = {8};
        check(scoped_journal.append(scoped_journal_store, healthy_transfer),
              "seed unrelated transfer with healthy snapshot evidence");
        healthy_transfer.event = RegionHandoffJournalEvent::SnapshotStaged;
        healthy_transfer.snapshot_sequence = next_package->manifest.sequence;
        check(scoped_journal.append(scoped_journal_store, healthy_transfer),
              "record unrelated transfer snapshot milestone");

        MemoryRegionSnapshotStore scoped_snapshots;
        const auto& scoped_payload = snapshot_store.records.at(9001).payload;
        check(scoped_snapshots.write(9800, next_package->manifest, scoped_payload) ==
                  RegionStateSnapshotStoreWriteResult::Durable,
              "seed durable snapshot before simulating damaged inventory");
        auto healthy_manifest = next_package->manifest;
        healthy_manifest.region = {8};
        check(scoped_snapshots.write(9801, healthy_manifest, scoped_payload) ==
                  RegionStateSnapshotStoreWriteResult::Durable,
              "seed unrelated healthy durable snapshot");

        RegionSnapshotStoreInspection scoped_inventory;
        scoped_inventory.health = RegionSnapshotStoreHealth::NeedsReconciliation;
        scoped_inventory.files.push_back({"9800.dwss", RegionSnapshotStoreFileKind::Snapshot,
                                          9800, scoped_payload.size() + 96, true, false});
        scoped_inventory.files.push_back({"9801.dwss", RegionSnapshotStoreFileKind::Snapshot,
                                          9801, scoped_payload.size() + 96, true, true});
        RegionAuthority scoped_authority;
        WorldRegionDirectory scoped_directory;
        const auto scoped_assessment = assess_region_handoff_startup_read_only(
            scoped_inventory, scoped_journal, scoped_snapshots,
            scoped_authority, scoped_directory);
        const auto damaged = std::find_if(scoped_assessment.transfers.begin(),
            scoped_assessment.transfers.end(), [](const auto& transfer) {
                return transfer.record.transfer_id == 9800;
            });
        const auto healthy = std::find_if(scoped_assessment.transfers.begin(),
            scoped_assessment.transfers.end(), [](const auto& transfer) {
                return transfer.record.transfer_id == 9801;
            });
        check(damaged != scoped_assessment.transfers.end() &&
                  !damaged->snapshot_evidence_consistent &&
                  damaged->snapshot_findings.size() == 1 &&
                  damaged->snapshot_findings.front().transfer_id == 9800,
              "attribute damaged snapshot evidence only to its transfer");
        check(healthy != scoped_assessment.transfers.end() &&
                  healthy->snapshot_evidence_consistent &&
                  healthy->snapshot_findings.empty(),
              "preserve unrelated transfer snapshot evidence in a recoverable inventory");
        check(!scoped_assessment.snapshot_reconciliation.consistent() &&
                  scoped_assessment.requires_host_inspection(),
              "aggregate startup assessment still requires inspection for damaged inventory");

        scoped_inventory.files.push_back({"unclassified.bin",
            RegionSnapshotStoreFileKind::Other, 0, 12, true, false});
        const auto global_assessment = assess_region_handoff_startup_read_only(
            scoped_inventory, scoped_journal, scoped_snapshots,
            scoped_authority, scoped_directory);
        check(std::all_of(global_assessment.transfers.begin(), global_assessment.transfers.end(),
                  [](const auto& transfer) { return !transfer.snapshot_evidence_consistent; }),
              "store-wide zero-ID finding taints every transfer snapshot assessment");
    }

    // A non-healthy inventory without any specific finding is still an
    // incomplete observation. Do not infer clean snapshot evidence merely
    // because this transfer has not yet journaled a snapshot milestone.
    {
        MemoryHandoffJournalStore uncertain_journal_store;
        RegionHandoffJournal uncertain_journal;
        RegionHandoffJournalRecord pending;
        pending.transfer_id = 9810;
        pending.region = {7};
        pending.source = {10};
        pending.target = {20};
        pending.source_epoch = 4;
        check(uncertain_journal.append(uncertain_journal_store, pending),
              "seed transfer with incomplete snapshot inventory");

        RegionSnapshotStoreInspection uncertain_inventory;
        uncertain_inventory.health = RegionSnapshotStoreHealth::NeedsReconciliation;
        MemoryRegionSnapshotStore uncertain_snapshots;
        RegionAuthority uncertain_authority;
        WorldRegionDirectory uncertain_directory;
        const auto uncertain_assessment = assess_region_handoff_startup_read_only(
            uncertain_inventory, uncertain_journal, uncertain_snapshots,
            uncertain_authority, uncertain_directory);
        check(uncertain_assessment.snapshot_reconciliation.findings.empty() &&
                  uncertain_assessment.transfers.size() == 1 &&
                  !uncertain_assessment.transfers.front().snapshot_evidence_consistent &&
                  uncertain_assessment.transfers.front().snapshot_findings.empty(),
              "do not mark transfer snapshot evidence clean when inventory is incomplete without findings");
        check(!uncertain_assessment.snapshot_reconciliation.consistent() &&
                  uncertain_assessment.requires_host_inspection(),
              "incomplete snapshot inventory still requires startup host inspection");
    }

    // Exercise startup attribution and region-conflict grouping at scale.
    // Every journal transfer has one transfer-scoped inventory finding and a
    // unique region, so neither the finding index nor conflict index can rely
    // on small input sizes.
    {
        constexpr std::uint64_t startup_stress_count = 2048;
        MemoryHandoffJournalStore stress_journal_store;
        RegionHandoffJournal stress_journal;
        RegionSnapshotStoreInspection stress_inventory;
        stress_inventory.health = RegionSnapshotStoreHealth::NeedsReconciliation;
        stress_inventory.files.reserve(startup_stress_count);
        for (std::uint64_t id = 1; id <= startup_stress_count; ++id) {
            RegionHandoffJournalRecord record;
            record.transfer_id = 200000 + id;
            record.region = {300000 + id};
            record.source = {10};
            record.target = {20};
            record.source_epoch = 1;
            check(stress_journal.append(stress_journal_store, record),
                  "seed large startup assessment journal");
            stress_inventory.files.push_back({
                "unclassified-" + std::to_string(record.transfer_id) + ".bin",
                RegionSnapshotStoreFileKind::Other, record.transfer_id, 8, true, false});
        }
        MemoryRegionSnapshotStore stress_snapshots;
        RegionAuthority stress_authority;
        WorldRegionDirectory stress_directory;
        const auto stress_assessment = assess_region_handoff_startup_read_only(
            stress_inventory, stress_journal, stress_snapshots,
            stress_authority, stress_directory);
        check(stress_assessment.transfers.size() == startup_stress_count &&
                  stress_assessment.snapshot_reconciliation.findings.size() == startup_stress_count,
              "large startup assessment preserves every transfer and inventory finding");
        check(std::all_of(stress_assessment.transfers.begin(), stress_assessment.transfers.end(),
                  [](const auto& transfer) {
                      return !transfer.snapshot_evidence_consistent &&
                             transfer.snapshot_findings.size() == 1 &&
                             transfer.snapshot_findings.front().transfer_id ==
                                 transfer.record.transfer_id;
                  }),
              "large startup assessment attributes findings to the matching transfer");
        check(stress_assessment.conflicting_regions.empty(),
              "large startup assessment does not invent conflicts across distinct regions");
    }

    RegionStateTransferLimits tiny = limits;
    tiny.max_entities = 1;
    check(!make_region_state_transfer(snapshot, {20}, tiny), "enforce entity count cap");
    tiny = limits;
    tiny.max_payload_bytes = 32;
    check(!make_region_state_transfer(snapshot, {20}, tiny), "enforce payload byte cap");
    check(outside.value != 0 && b.value != 0, "fixture entities remain valid");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region state transfer tests: PASS\n";
    return failures ? 1 : 0;
}
