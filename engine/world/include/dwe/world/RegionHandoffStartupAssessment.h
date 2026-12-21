#pragma once

#include "dwe/world/RegionHandoffRecovery.h"
#include "dwe/world/RegionSnapshotReconciliation.h"

#include <algorithm>
#include <cstdint>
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

    // More than one unresolved handoff for a region is ambiguous even when each
    // individual journal/lease/route assessment looks locally plausible. Keep
    // terminal histories out of this check so a later sequential migration is valid.
    for (std::size_t i = 0; i < assessment.transfers.size(); ++i) {
        const auto& first = assessment.transfers[i];
        if (first.disposition == RegionHandoffRecoveryDisposition::TerminalAborted ||
            first.disposition == RegionHandoffRecoveryDisposition::TerminalActivated)
            continue;

        auto conflict = std::find_if(assessment.conflicting_regions.begin(),
                                     assessment.conflicting_regions.end(),
            [&](const RegionHandoffStartupRegionConflict& item) {
                return item.region == first.record.region;
            });
        if (conflict == assessment.conflicting_regions.end()) {
            std::vector<std::uint64_t> ids{first.record.transfer_id};
            for (std::size_t j = i + 1; j < assessment.transfers.size(); ++j) {
                const auto& other = assessment.transfers[j];
                if (other.record.region == first.record.region &&
                    other.disposition != RegionHandoffRecoveryDisposition::TerminalAborted &&
                    other.disposition != RegionHandoffRecoveryDisposition::TerminalActivated)
                    ids.push_back(other.record.transfer_id);
            }
            if (ids.size() > 1)
                assessment.conflicting_regions.push_back({first.record.region, std::move(ids)});
        }
    }
    return assessment;
}

} // namespace dwe::world
