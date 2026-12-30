#pragma once

#include "dwe/world/WorldRegionDirectory.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace dwe::world {

// Coordinates an authoritative lease store with this process's routing-directory view.
// All calls must be serialized on the host's world/control-plane thread. A production
// multi-process deployment must inject a shared, linearizable IRegionAuthorityStore; the
// default RegionAuthority implementation is intentionally in-memory and process-local.
struct RegionReconciliationPageResult {
    RegionID next_after{};
    bool has_more{false};
    std::uint64_t authority_revision{0};
    bool authority_changed{false};
    std::size_t processed{0};
    std::size_t reconciled{0};
    std::vector<RegionID> rejected_regions;
};

class RegionMigrationCoordinator {
public:
    RegionMigrationCoordinator(IRegionAuthorityStore& authority, WorldRegionDirectory& directory)
        : authority_(authority), directory_(directory) {}

    bool assign_region(RegionID region, ServerID owner) {
        if (!region || !owner) return false;

        // A process may already have a stale route from before a crash/reconnect.
        // Resolve an existing durable lease first: the local "region absent" check
        // must not prevent startup reconciliation from repairing that route.
        const auto existing_lease = authority_.lease(region);
        if (existing_lease) {
            const bool reconciled = directory_.reconcile_authority(
                region, existing_lease->owner, existing_lease->epoch);
            return reconciled && existing_lease->owner == owner &&
                   existing_lease->epoch == 1;
        }

        if (!directory_.can_assign_region(region, owner, 1)) return false;

        // A shared store can commit the initial lease and lose the acknowledgement.
        // Resolve the outcome from the authoritative read before publishing locally.
        (void)authority_.assign(region, owner);
        const auto lease = authority_.lease(region);
        if (!lease) return false;
        if (lease->owner == owner && lease->epoch == 1) {
            return directory_.assign_region(region, owner, lease->epoch) ||
                   directory_.reconcile_authority(region, lease->owner, lease->epoch);
        }

        // Another writer may have established a different authoritative lease.
        // Converge the local cache when possible, but never report this assignment
        // request as successful.
        (void)directory_.reconcile_authority(region, lease->owner, lease->epoch);
        return false;
    }

    bool begin_migration(RegionID region, ServerID expected_owner,
                         ServerID target, std::uint64_t expected_epoch) {
        const auto lease = authority_.lease(region);
        const auto route = directory_.lookup(region);
        if (!lease || !route || lease->owner != expected_owner ||
            lease->epoch != expected_epoch || route->owner != expected_owner ||
            route->epoch != expected_epoch || route->status != RegionRouteStatus::Active)
            return false;
        return directory_.begin_migration(region, expected_owner, target, expected_epoch);
    }

    // The host must complete state preparation/freeze before calling this method.
    // The authority lease is fenced first; the route is then published at the same epoch.
    bool commit_migration(RegionID region, ServerID expected_owner, ServerID target,
                          std::uint64_t expected_epoch) {
        if (expected_epoch == std::numeric_limits<std::uint64_t>::max()) return false;
        const auto next_epoch = expected_epoch + 1;
        const auto lease = authority_.lease(region);
        if (!lease || lease->owner != expected_owner || lease->epoch != expected_epoch ||
            !authority_.can_transfer(region, expected_owner, expected_epoch, target) ||
            !directory_.can_commit_migration(region, expected_owner, target,
                                             expected_epoch, next_epoch)) return false;

        if (!authority_.transfer(region, expected_owner, expected_epoch, target)) {
            // A remote store can commit the CAS and lose its acknowledgement. Resolve
            // that outcome from the authoritative lease before treating it as a failure.
            const auto observed_lease = authority_.lease(region);
            if (!observed_lease) return false;
            if (observed_lease->owner == target && observed_lease->epoch == next_epoch) {
                // The requested transfer committed: publish the exact durable owner/epoch
                // locally and report success rather than leaving the route stuck Migrating.
                return directory_.reconcile_authority(region, observed_lease->owner,
                                                      observed_lease->epoch);
            }
            if (observed_lease->owner == expected_owner &&
                observed_lease->epoch == expected_epoch) {
                // The old lease is still current, so the transfer did not commit.
                return false;
            }
            // Another writer may have won. Converge the local route to that lease, but
            // do not report this caller's transfer as successful.
            (void)directory_.reconcile_authority(region, observed_lease->owner,
                                                 observed_lease->epoch);
            return false;
        }

        const auto committed_lease = authority_.lease(region);
        if (!committed_lease) return false;
        if (committed_lease->owner != target || committed_lease->epoch != next_epoch) {
            // The authority may have advanced again before the verification read.
            (void)directory_.reconcile_authority(region, committed_lease->owner,
                                                 committed_lease->epoch);
            return false;
        }

        // With serialized access, the preflight above makes this directory commit deterministic.
        return directory_.commit_migration(region, expected_owner, target,
                                           expected_epoch, next_epoch) ||
               directory_.reconcile_authority(region, committed_lease->owner,
                                              committed_lease->epoch);
    }

    // Reconcile one local route from the authoritative lease store after startup,
    // a control-plane reconnect, or a crash between authority transfer and route publish.
    // The backing store read must be authoritative; this does not recover world state.
    bool reconcile_region(RegionID region) {
        const auto lease = authority_.lease(region);
        return lease && directory_.reconcile_authority(region, lease->owner, lease->epoch);
    }

    // Reconcile one bounded keyset page. Rejected region IDs are returned to the host
    // for diagnostics/retry; the cursor still advances so one bad lease cannot stall startup.
    // Call repeatedly with the returned next_after while has_more is true.
    std::optional<RegionReconciliationPageResult> reconcile_page(
        RegionID after_region, std::size_t limit,
        std::optional<std::uint64_t> expected_authority_revision = std::nullopt) {
        if (limit == 0 || limit > kMaxRegionAuthorityPageSize) return std::nullopt;
        const auto page = authority_.list_leases_after(after_region, limit);
        if (!page || page->leases.size() > limit ||
            (page->has_more && page->leases.empty()) ||
            (page->leases.empty() && page->next_after != after_region)) return std::nullopt;

        // Validate the complete keyset page before changing the local directory.
        // A broken cursor or unordered/invalid lease must not cause skipped regions,
        // repeated scans, or partial application of a malformed page.
        RegionID previous = after_region;
        for (const auto& record : page->leases) {
            if (!record.region || record.region.value <= previous.value ||
                !record.lease.owner || record.lease.epoch == 0) return std::nullopt;
            previous = record.region;
        }
        if (!page->leases.empty() && page->next_after != previous) return std::nullopt;

        RegionReconciliationPageResult result;
        result.next_after = page->next_after;
        result.has_more = page->has_more;
        result.authority_revision = page->revision;
        if (expected_authority_revision &&
            *expected_authority_revision != page->revision) {
            result.authority_changed = true;
            return result;
        }
        // Reject a snapshot that became stale after it was read but before
        // applying any routes. The post-apply check below closes the remaining race
        // window while the local directory is being updated.
        if (!authority_.is_revision_current(page->revision)) {
            result.authority_changed = true;
            return result;
        }

        result.processed = page->leases.size();
        result.rejected_regions.reserve(page->leases.size());
        for (const auto& record : page->leases) {
            if (directory_.reconcile_authority(record.region, record.lease.owner,
                                               record.lease.epoch)) {
                ++result.reconciled;
            } else {
                result.rejected_regions.push_back(record.region);
            }
        }

        // The snapshot revision can change while this page is being applied locally.
        // Fence every page, not only the terminal bootstrap page, so callers stop a
        // multi-page scan as soon as its snapshot is no longer current.
        result.authority_changed = !authority_.is_revision_current(page->revision);
        return result;
    }

    bool abort_migration(RegionID region, ServerID expected_owner,
                         std::uint64_t expected_epoch) {
        const auto lease = authority_.lease(region);
        if (!lease || lease->owner != expected_owner || lease->epoch != expected_epoch)
            return false;
        return directory_.abort_migration(region, expected_owner, expected_epoch);
    }

    bool is_authority_revision_current(std::uint64_t expected_revision) const {
        return authority_.is_revision_current(expected_revision);
    }

    bool is_authority(RegionID region, ServerID server,
                      std::uint64_t expected_epoch) const {
        const auto lease = authority_.lease(region);
        const auto route = directory_.lookup(region);
        return lease && route && lease->owner == server && lease->epoch == expected_epoch &&
               route->owner == server && route->epoch == expected_epoch &&
               (route->status == RegionRouteStatus::Active ||
                route->status == RegionRouteStatus::Migrating);
    }

    std::optional<RegionRoute> lookup(RegionID region) const {
        return directory_.lookup(region);
    }

private:
    IRegionAuthorityStore& authority_;
    WorldRegionDirectory& directory_;
};

} // namespace dwe::world
