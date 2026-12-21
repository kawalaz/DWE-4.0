#pragma once

#include "dwe/world/RegionHandoffRecovery.h"
#include "dwe/world/RegionSnapshotReconciliation.h"

#include <algorithm>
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

struct RegionHandoffStartupAssessment {
    RegionSnapshotReconciliationReport snapshot_reconciliation;
    std::vector<RegionHandoffStartupTransferAssessment> transfers;

    bool requires_host_inspection() const noexcept {
        if (!snapshot_reconciliation.consistent()) return true;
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
    return assessment;
}

} // namespace dwe::world
