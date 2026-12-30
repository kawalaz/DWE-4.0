#pragma once

#include "dwe/world/RegionHandoffJournal.h"
#include "dwe/world/WorldRegionDirectory.h"

#include <limits>
#include <optional>

namespace dwe::world {

// Read-only startup assessment. It deliberately does not replay callbacks, mutate
// authority, repair routes, or activate staged target state.
enum class RegionHandoffRecoveryDisposition : std::uint8_t {
    NoJournalRecord,
    PreFenceNeedsHostDecision,
    AbortPendingHostRelease,
    CommitIntentNotAppliedNeedsReconciliation,
    ReconciliationRequiredNeedsHostInspection,
    AuthorityCommittedAwaitingActivation,
    TerminalAborted,
    TerminalActivated,
    StateMismatch
};

inline RegionHandoffRecoveryDisposition assess_region_handoff_recovery(
    const std::optional<RegionHandoffJournalRecord>& record,
    const std::optional<RegionLease>& lease,
    const std::optional<RegionRoute>& route) noexcept {
    using E = RegionHandoffJournalEvent;
    using D = RegionHandoffRecoveryDisposition;

    if (!record) return D::NoJournalRecord;
    if (!region_handoff_journal_detail::valid(*record)) return D::StateMismatch;
    // The marker itself means a prior side effect may have crossed an unknown
    // boundary. Missing or unavailable lease/route observations must not downgrade
    // that ambiguity to an ordinary state mismatch.
    if (record->event == E::ReconciliationRequired)
        return D::ReconciliationRequiredNeedsHostInspection;

    if (!lease || !route || !record->region || route->region != record->region ||
        !record->source || !record->target ||
        record->source == record->target || record->source_epoch == 0)
        return D::StateMismatch;

    const auto event_value = static_cast<std::uint8_t>(record->event);
    if (event_value < static_cast<std::uint8_t>(E::Begun) || event_value > 12)
        return D::StateMismatch;

    const auto source_epoch = record->source_epoch;
    if (source_epoch == std::numeric_limits<std::uint64_t>::max())
        return D::StateMismatch;
    const auto target_epoch = source_epoch + 1;

    const bool source_lease = lease->owner == record->source && lease->epoch == source_epoch;
    const bool source_route = route->owner == record->source && route->epoch == source_epoch;
    const bool target_lease = lease->owner == record->target && lease->epoch == target_epoch;
    const bool target_route = route->owner == record->target && route->epoch == target_epoch;

    if (source_lease && source_route) {
        const bool source_route_stable =
            (route->status == RegionRouteStatus::Active ||
             route->status == RegionRouteStatus::Unavailable) && !route->migration_target;
        const bool source_route_migrating =
            route->status == RegionRouteStatus::Migrating &&
            route->migration_target == record->target;
        if (!source_route_stable && !source_route_migrating)
            return D::StateMismatch;

        if (record->event == E::Aborted)
            return source_route_stable ? D::TerminalAborted : D::StateMismatch;
        if (record->event == E::Activated || record->event == E::AuthorityCommitted ||
            record->event == E::ActivationIntent)
            return D::StateMismatch;
        if (record->event == E::AbortIntent)
            return D::AbortPendingHostRelease;
        if (record->event == E::AuthorityCommitIntent)
            return source_route_migrating
                ? D::CommitIntentNotAppliedNeedsReconciliation : D::StateMismatch;
        return D::PreFenceNeedsHostDecision;
    }

    if (target_lease && target_route) {
        if (record->event == E::Aborted) return D::StateMismatch;
        const bool target_route_stable =
            (route->status == RegionRouteStatus::Active ||
             route->status == RegionRouteStatus::Unavailable) && !route->migration_target;
        if (record->event == E::Activated)
            return target_route_stable ? D::TerminalActivated : D::StateMismatch;
        if (record->event == E::Begun || record->event == E::SnapshotStaged ||
            record->event == E::SourceFreezeIntent || record->event == E::SourceFrozen ||
            record->event == E::FinalDeltaSealed || record->event == E::AbortIntent)
            return D::StateMismatch;
        if ((route->status == RegionRouteStatus::Active ||
             route->status == RegionRouteStatus::Unavailable) && !route->migration_target)
            return D::AuthorityCommittedAwaitingActivation;
    }
    return D::StateMismatch;
}

} // namespace dwe::world
