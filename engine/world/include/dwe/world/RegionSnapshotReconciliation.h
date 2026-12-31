#pragma once

#include "dwe/world/RegionHandoffJournal.h"
#include "dwe/world/RegionStateTransferFileStore.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace dwe::world {

// Read-only comparison between the durable journal's latest transfer milestones
// and the snapshot-store inventory. This produces findings only: it never stages,
// activates, repairs, adopts, or deletes snapshot data.
//
// Operational consistency requirement: stop snapshot writers before collecting
// the inspection and keep the store directory unchanged until reconciliation
// finishes. The store mutex coordinates one object instance only; inspection and
// subsequent reads are separate operations and do not pin filesystem objects.
// The create-only writer API protects normal publishers, but cannot prevent an
// external process or operator from replacing files between those operations.
enum class RegionSnapshotReconciliationIssue : std::uint8_t {
    StoreUnreadable,
    StoreEntryNeedsReview,
    OrphanSnapshot,
    SnapshotWithoutJournalMilestone,
    SnapshotUnreadable,
    SnapshotManifestMismatch,
    JournalSnapshotMissing
};

struct RegionSnapshotReconciliationFinding {
    RegionSnapshotReconciliationIssue issue{RegionSnapshotReconciliationIssue::StoreEntryNeedsReview};
    std::uint64_t transfer_id{};
    std::string filename;
};

struct RegionSnapshotReconciliationReport {
    RegionSnapshotStoreHealth store_health{RegionSnapshotStoreHealth::Unreadable};
    std::vector<RegionSnapshotReconciliationFinding> findings;

    bool consistent() const noexcept {
        return store_health == RegionSnapshotStoreHealth::Healthy && findings.empty();
    }
};

inline RegionSnapshotReconciliationReport reconcile_region_snapshots_read_only(
    const RegionSnapshotStoreInspection& inspection,
    const RegionHandoffJournal& journal,
    const IRegionStateSnapshotStore& snapshots) {
    RegionSnapshotReconciliationReport report;
    report.store_health = inspection.health;

    if (inspection.health == RegionSnapshotStoreHealth::Unreadable) {
        report.findings.push_back({RegionSnapshotReconciliationIssue::StoreUnreadable, 0, {}});
        return report;
    }

    const auto records = journal.latest_records();
    std::vector<const RegionHandoffJournalRecord*> ordered_records;
    ordered_records.reserve(records.size());
    for (const auto& record : records) ordered_records.push_back(&record);
    std::sort(ordered_records.begin(), ordered_records.end(),
        [](const auto* left, const auto* right) {
            return left->transfer_id < right->transfer_id;
        });

    std::vector<std::uint64_t> snapshot_ids;
    snapshot_ids.reserve(inspection.files.size());
    for (const auto& file : inspection.files) {
        if (file.kind == RegionSnapshotStoreFileKind::Snapshot && file.regular_file)
            snapshot_ids.push_back(file.transfer_id);
    }
    std::sort(snapshot_ids.begin(), snapshot_ids.end());
    std::vector<std::uint64_t> duplicate_snapshot_ids;
    for (std::size_t i = 1; i < snapshot_ids.size(); ++i) {
        if (snapshot_ids[i] == snapshot_ids[i - 1] &&
            (duplicate_snapshot_ids.empty() ||
             duplicate_snapshot_ids.back() != snapshot_ids[i])) {
            duplicate_snapshot_ids.push_back(snapshot_ids[i]);
        }
    }

    std::vector<std::uint64_t> observed_snapshot_ids;
    observed_snapshot_ids.reserve(snapshot_ids.size());

    for (const auto& file : inspection.files) {
        if (file.kind == RegionSnapshotStoreFileKind::Snapshot && file.regular_file) {
            if (std::binary_search(duplicate_snapshot_ids.begin(),
                                   duplicate_snapshot_ids.end(), file.transfer_id)) {
                if (!std::binary_search(observed_snapshot_ids.begin(),
                                        observed_snapshot_ids.end(), file.transfer_id)) {
                    observed_snapshot_ids.insert(
                        std::lower_bound(observed_snapshot_ids.begin(),
                                         observed_snapshot_ids.end(), file.transfer_id),
                        file.transfer_id);
                    report.findings.push_back({
                        RegionSnapshotReconciliationIssue::StoreEntryNeedsReview,
                        file.transfer_id, file.filename});
                }
                continue;
            }
            observed_snapshot_ids.insert(
                std::lower_bound(observed_snapshot_ids.begin(),
                                 observed_snapshot_ids.end(), file.transfer_id),
                file.transfer_id);
            if (!file.verified_snapshot) {
                report.findings.push_back({
                    RegionSnapshotReconciliationIssue::SnapshotUnreadable,
                    file.transfer_id, file.filename});
                continue;
            }
        } else {
            report.findings.push_back({
                RegionSnapshotReconciliationIssue::StoreEntryNeedsReview,
                file.transfer_id, file.filename});
            continue;
        }
        const auto record_it = std::lower_bound(
            ordered_records.begin(), ordered_records.end(), file.transfer_id,
            [](const auto* record, std::uint64_t id) {
                return record->transfer_id < id;
            });
        if (record_it == ordered_records.end() ||
            (*record_it)->transfer_id != file.transfer_id) {
            report.findings.push_back({
                RegionSnapshotReconciliationIssue::OrphanSnapshot,
                file.transfer_id, file.filename});
            continue;
        }
        const auto& record = **record_it;

        StoredRegionStateSnapshot stored;
        if (!snapshots.read(file.transfer_id, stored)) {
            report.findings.push_back({
                RegionSnapshotReconciliationIssue::SnapshotUnreadable,
                file.transfer_id, file.filename});
            continue;
        }

        if (record.snapshot_sequence == 0) {
            report.findings.push_back({
                RegionSnapshotReconciliationIssue::SnapshotWithoutJournalMilestone,
                file.transfer_id, file.filename});
            continue;
        }

        const auto& manifest = stored.manifest;
        if (manifest.region != record.region ||
            manifest.source != record.source ||
            manifest.target != record.target ||
            manifest.source_epoch != record.source_epoch ||
            manifest.sequence != record.snapshot_sequence) {
            report.findings.push_back({
                RegionSnapshotReconciliationIssue::SnapshotManifestMismatch,
                file.transfer_id, file.filename});
        }
    }

    for (const auto* record : ordered_records) {
        if (record->snapshot_sequence == 0) continue;
        if (!std::binary_search(observed_snapshot_ids.begin(),
                                observed_snapshot_ids.end(), record->transfer_id)) {
            report.findings.push_back({
                RegionSnapshotReconciliationIssue::JournalSnapshotMissing,
                record->transfer_id, {}});
        }
    }

    return report;
}

} // namespace dwe::world
