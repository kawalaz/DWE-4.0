#pragma once

#include "dwe/world/RegionHandoffRecovery.h"
#include "dwe/world/RegionSnapshotReconciliation.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

namespace dwe::world {

// Combined, read-only startup view. Snapshot evidence and authority/routing
// state remain separate inputs; neither is allowed to repair or advance the other.
struct RegionHandoffStartupTransferAssessment {
    RegionHandoffJournalRecord record{};
    RegionHandoffRecoveryDisposition disposition{
        RegionHandoffRecoveryDisposition::StateMismatch};
    bool snapshot_evidence_consistent{false};
};

struct RegionHandoffStartupRegionConflict {
    RegionID region{};
    std::vector<std::uint64_t> transfer_ids;
    ServerID expected_source{};
    ServerID expected_target{};
    std::uint64_t expected_source_epoch{0};
    bool source_conflict{false};
    bool target_conflict{false};
    bool source_epoch_conflict{false};

    bool has_identity_conflict() const noexcept {
        return source_conflict || target_conflict || source_epoch_conflict;
    }
};

struct RegionHandoffStartupAssessment {
    RegionSnapshotReconciliationReport snapshot_reconciliation;
    std::vector<RegionHandoffStartupTransferAssessment> transfers;
    std::vector<RegionHandoffStartupRegionConflict> conflicting_regions;

    bool has_conflicting_transfers() const noexcept { return !conflicting_regions.empty(); }

    bool requires_host_inspection() const noexcept {
        if (!snapshot_reconciliation.consistent() || has_conflicting_transfers()) return true;
        return std::any_of(transfers.begin(), transfers.end(),
            [](const RegionHandoffStartupTransferAssessment& transfer) {
                return transfer.disposition != RegionHandoffRecoveryDisposition::TerminalAborted &&
                       transfer.disposition != RegionHandoffRecoveryDisposition::TerminalActivated;
            });
    }

    // "Consistent" means there is no unresolved snapshot or handoff state.
    // It does not authorize replay, route publication, or target activation.
    bool consistent() const noexcept { return !requires_host_inspection(); }
};

inline RegionHandoffStartupAssessment assess_region_handoff_startup_read_only(
    const RegionSnapshotStoreInspection& inspection,
    const RegionHandoffJournal& journal,
    const IRegionStateSnapshotStore& snapshots,
    const IRegionAuthorityStore& authority,
    const WorldRegionDirectory& directory) {
    RegionHandoffStartupAssessment assessment;
    assessment.snapshot_reconciliation =
        reconcile_region_snapshots_read_only(inspection, journal, snapshots);

    const auto records = journal.latest_records();
    assessment.transfers.reserve(records.size());
    for (const auto& record : records) {
        const auto lease = authority.lease(record.region);
        const auto route = directory.lookup(record.region);
        const auto disposition = assess_region_handoff_recovery(record, lease, route);

        const bool snapshot_evidence_consistent =
            inspection.health == RegionSnapshotStoreHealth::Healthy &&
            std::none_of(assessment.snapshot_reconciliation.findings.begin(),
                         assessment.snapshot_reconciliation.findings.end(),
                [&](const RegionSnapshotReconciliationFinding& finding) {
                    // A zero transfer ID denotes a store-wide observation failure.
                    return finding.transfer_id == 0 || finding.transfer_id == record.transfer_id;
                });

        assessment.transfers.push_back(
            {record, disposition, snapshot_evidence_consistent});
    }

    // Group every unresolved transfer for a region and retain which parts of
    // their expected handoff identity disagree. A shared region alone is already
    // ambiguous; differing source, target, or source epoch makes the conflict
    // more specific for an operator, but never selects a winning transfer.
    for (const auto& transfer : assessment.transfers) {
        if (transfer.disposition == RegionHandoffRecoveryDisposition::TerminalAborted ||
            transfer.disposition == RegionHandoffRecoveryDisposition::TerminalActivated)
            continue;

        auto conflict = std::find_if(assessment.conflicting_regions.begin(),
                                     assessment.conflicting_regions.end(),
            [&](const RegionHandoffStartupRegionConflict& item) {
                return item.region == transfer.record.region;
            });
        if (conflict == assessment.conflicting_regions.end()) {
            assessment.conflicting_regions.push_back({
                transfer.record.region, {transfer.record.transfer_id},
                transfer.record.source, transfer.record.target,
                transfer.record.source_epoch, false, false, false});
            continue;
        }

        conflict->transfer_ids.push_back(transfer.record.transfer_id);
        conflict->source_conflict =
            conflict->source_conflict || conflict->expected_source != transfer.record.source;
        conflict->target_conflict =
            conflict->target_conflict || conflict->expected_target != transfer.record.target;
        conflict->source_epoch_conflict =
            conflict->source_epoch_conflict ||
            conflict->expected_source_epoch != transfer.record.source_epoch;
    }
    assessment.conflicting_regions.erase(
        std::remove_if(assessment.conflicting_regions.begin(),
                       assessment.conflicting_regions.end(),
            [](const RegionHandoffStartupRegionConflict& conflict) {
                return conflict.transfer_ids.size() < 2;
            }),
        assessment.conflicting_regions.end());
    return assessment;
}

} // namespace dwe::world
