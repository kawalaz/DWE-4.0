#pragma once

#include "dwe/world/RegionHandoffRecovery.h"
#include "dwe/world/RegionSnapshotReconciliation.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <vector>

namespace dwe::world {

// Combined, read-only startup view. Snapshot evidence and authority/routing
// state remain separate inputs; neither is allowed to repair or advance the other.
struct RegionHandoffStartupTransferAssessment {
    RegionHandoffJournalRecord record{};
    RegionHandoffRecoveryDisposition disposition{
        RegionHandoffRecoveryDisposition::StateMismatch};
    bool snapshot_evidence_consistent{false};
    std::vector<RegionSnapshotReconciliationFinding> snapshot_findings;
    bool lease_present{false};
    bool route_present{false};
    bool lease_matches_source{false};
    bool lease_matches_target{false};
    bool route_matches_source{false};
    bool route_matches_target{false};
    bool lease_route_disagreement{false};

    bool authority_route_consistent() const noexcept {
        return lease_present && route_present && !lease_route_disagreement &&
               ((lease_matches_source && route_matches_source) ||
                (lease_matches_target && route_matches_target));
    }

    bool requires_host_inspection() const noexcept {
        return !snapshot_evidence_consistent || !authority_route_consistent() ||
               (disposition != RegionHandoffRecoveryDisposition::TerminalAborted &&
                disposition != RegionHandoffRecoveryDisposition::TerminalActivated);
    }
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
    bool journal_recovery_required{false};
    RegionHandoffJournalRecoveryIssue journal_recovery_issue{RegionHandoffJournalRecoveryIssue::None};
    std::size_t journal_failed_record_index{0};
    std::uint64_t journal_failed_sequence{0};
    std::vector<RegionHandoffStartupTransferAssessment> transfers;
    std::vector<RegionHandoffStartupRegionConflict> conflicting_regions;

    bool has_conflicting_transfers() const noexcept { return !conflicting_regions.empty(); }

    bool requires_host_inspection() const noexcept {
        if (journal_recovery_required || !snapshot_reconciliation.consistent() ||
            has_conflicting_transfers()) return true;
        return std::any_of(transfers.begin(), transfers.end(),
            [](const RegionHandoffStartupTransferAssessment& transfer) {
                return transfer.requires_host_inspection();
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
    assessment.journal_recovery_required = journal.recovery_required();
    assessment.journal_recovery_issue = journal.recovery_issue();
    assessment.journal_failed_record_index = journal.failed_record_index();
    assessment.journal_failed_sequence = journal.failed_sequence();
    assessment.snapshot_reconciliation =
        reconcile_region_snapshots_read_only(inspection, journal, snapshots);

    const auto records = journal.latest_records();
    std::vector<const RegionSnapshotReconciliationFinding*> ordered_findings;
    ordered_findings.reserve(assessment.snapshot_reconciliation.findings.size());
    bool has_store_wide_finding = false;
    for (const auto& finding : assessment.snapshot_reconciliation.findings) {
        if (finding.transfer_id == 0) has_store_wide_finding = true;
        else ordered_findings.push_back(&finding);
    }
    std::sort(ordered_findings.begin(), ordered_findings.end(),
        [](const auto* left, const auto* right) {
            return left->transfer_id < right->transfer_id;
        });

    assessment.transfers.reserve(records.size());
    for (const auto& record : records) {
        const auto lease = authority.lease(record.region);
        const auto route = directory.lookup(record.region);
        const auto disposition = assess_region_handoff_recovery(record, lease, route);
        const bool target_epoch_valid =
            record.source_epoch != std::numeric_limits<std::uint64_t>::max();
        const auto target_epoch = target_epoch_valid ? record.source_epoch + 1 : 0;
        const bool lease_matches_source = lease && lease->owner == record.source &&
                                          lease->epoch == record.source_epoch;
        const bool lease_matches_target = lease && target_epoch_valid &&
                                          lease->owner == record.target && lease->epoch == target_epoch;
        const bool route_matches_source = route && route->owner == record.source &&
                                          route->epoch == record.source_epoch;
        const bool route_matches_target = route && target_epoch_valid &&
                                          route->owner == record.target && route->epoch == target_epoch;
        const bool lease_route_disagreement = lease && route &&
            (lease->owner != route->owner || lease->epoch != route->epoch);

        const bool snapshot_observation_available =
            inspection.health != RegionSnapshotStoreHealth::Unreadable &&
            (inspection.health == RegionSnapshotStoreHealth::Healthy ||
             !assessment.snapshot_reconciliation.findings.empty());
        const auto finding_begin = std::lower_bound(
            ordered_findings.begin(), ordered_findings.end(), record.transfer_id,
            [](const auto* finding, std::uint64_t id) {
                return finding->transfer_id < id;
            });
        const auto finding_end = std::upper_bound(
            finding_begin, ordered_findings.end(), record.transfer_id,
            [](std::uint64_t id, const auto* finding) {
                return id < finding->transfer_id;
            });
        const bool snapshot_evidence_consistent =
            snapshot_observation_available && !has_store_wide_finding &&
            finding_begin == finding_end;

        RegionHandoffStartupTransferAssessment transfer;
        transfer.record = record;
        transfer.disposition = disposition;
        transfer.snapshot_evidence_consistent = snapshot_evidence_consistent;
        transfer.snapshot_findings.reserve(
            static_cast<std::size_t>(finding_end - finding_begin));
        for (auto finding = finding_begin; finding != finding_end; ++finding)
            transfer.snapshot_findings.push_back(**finding);
        transfer.lease_present = lease.has_value();
        transfer.route_present = route.has_value();
        transfer.lease_matches_source = lease_matches_source;
        transfer.lease_matches_target = lease_matches_target;
        transfer.route_matches_source = route_matches_source;
        transfer.route_matches_target = route_matches_target;
        transfer.lease_route_disagreement = lease_route_disagreement;
        assessment.transfers.push_back(transfer);
    }

    // Group every unresolved transfer for a region and retain which parts of
    // their expected handoff identity disagree. A shared region alone is already
    // ambiguous; differing source, target, or source epoch makes the conflict
    // more specific for an operator, but never selects a winning transfer.
    std::unordered_map<std::uint64_t, std::size_t> conflict_indices;
    conflict_indices.reserve(assessment.transfers.size());
    for (const auto& transfer : assessment.transfers) {
        if (transfer.disposition == RegionHandoffRecoveryDisposition::TerminalAborted ||
            transfer.disposition == RegionHandoffRecoveryDisposition::TerminalActivated)
            continue;

        const auto [index, inserted] = conflict_indices.emplace(
            transfer.record.region.value, assessment.conflicting_regions.size());
        if (inserted) {
            assessment.conflicting_regions.push_back({
                transfer.record.region, {transfer.record.transfer_id},
                transfer.record.source, transfer.record.target,
                transfer.record.source_epoch, false, false, false});
            continue;
        }

        auto& conflict = assessment.conflicting_regions[index->second];
        conflict.transfer_ids.push_back(transfer.record.transfer_id);
        conflict.source_conflict =
            conflict.source_conflict || conflict.expected_source != transfer.record.source;
        conflict.target_conflict =
            conflict.target_conflict || conflict.expected_target != transfer.record.target;
        conflict.source_epoch_conflict =
            conflict.source_epoch_conflict ||
            conflict.expected_source_epoch != transfer.record.source_epoch;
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
