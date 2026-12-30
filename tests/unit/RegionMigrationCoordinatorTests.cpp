#include "dwe/world/RegionMigrationCoordinator.h"
#include "dwe/world/RegionRoutingBootstrap.h"
#include "dwe/world/RegionRoutingAdmissionGate.h"

#include <iostream>

using namespace dwe::world;

namespace {
class CommitThenLoseTransferAcknowledgementStore final : public IRegionAuthorityStore {
public:
    explicit CommitThenLoseTransferAcknowledgementStore(IRegionAuthorityStore& backing)
        : backing_(backing) {}

    bool lose_next_assign_acknowledgement{false};
    bool lose_next_transfer_acknowledgement{false};
    bool fail_read_after_lost_transfer{false};
    mutable bool fail_next_lease_read{false};
    bool assign(RegionID region, ServerID owner) override {
        const bool committed = backing_.assign(region, owner);
        if (committed && lose_next_assign_acknowledgement) {
            lose_next_assign_acknowledgement = false;
            return false;
        }
        return committed;
    }
    bool can_transfer(RegionID region, ServerID expected_owner,
                      std::uint64_t expected_epoch, ServerID next_owner) const override {
        return backing_.can_transfer(region, expected_owner, expected_epoch, next_owner);
    }
    bool transfer(RegionID region, ServerID expected_owner,
                  std::uint64_t expected_epoch, ServerID next_owner) override {
        const bool committed = backing_.transfer(region, expected_owner, expected_epoch, next_owner);
        if (committed && lose_next_transfer_acknowledgement) {
            lose_next_transfer_acknowledgement = false;
            if (fail_read_after_lost_transfer) {
                fail_read_after_lost_transfer = false;
                fail_next_lease_read = true;
            }
            return false;
        }
        return committed;
    }
    std::optional<RegionLease> lease(RegionID region) const override {
        if (fail_next_lease_read) {
            fail_next_lease_read = false;
            return std::nullopt;
        }
        return backing_.lease(region);
    }
    bool is_revision_current(std::uint64_t revision) const override {
        return backing_.is_revision_current(revision);
    }
    std::optional<RegionAuthorityPage> list_leases_after(
        RegionID after_region, std::size_t limit) const override {
        return backing_.list_leases_after(after_region, limit);
    }
private:
    IRegionAuthorityStore& backing_;
};

class FixedPageAuthorityStore final : public IRegionAuthorityStore {
public:
    RegionAuthorityPage page;
    bool revision_current{true};
    bool invalidate_after_first_revision_check{false};
    mutable std::size_t revision_checks{0};
    bool assign(RegionID, ServerID) override { return false; }
    bool can_transfer(RegionID, ServerID, std::uint64_t, ServerID) const override { return false; }
    bool transfer(RegionID, ServerID, std::uint64_t, ServerID) override { return false; }
    std::optional<RegionLease> lease(RegionID region) const override {
        for (const auto& record : page.leases) {
            if (record.region == region) return record.lease;
        }
        return std::nullopt;
    }
    bool is_revision_current(std::uint64_t expected_revision) const override {
        const auto check_index = revision_checks++;
        return revision_current && page.revision == expected_revision &&
               (!invalidate_after_first_revision_check || check_index == 0);
    }
    std::optional<RegionAuthorityPage> list_leases_after(RegionID, std::size_t) const override {
        return page;
    }
};
} // namespace

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) {
            std::cerr << "FAIL: " << message << '\n';
            ++failures;
        }
    };

    RegionAuthority authority;
    WorldRegionDirectory directory;
    RegionMigrationCoordinator migration(authority, directory);

    check(directory.register_server({1}), "register source");
    check(directory.register_server({2}), "register target");
    check(!migration.assign_region({0}, {1}), "reject zero region");
    check(!migration.assign_region({5}, {99}), "reject unknown server");
    check(migration.assign_region({5}, {1}), "assign region through coordinator");

    auto lease = authority.lease({5});
    auto route = migration.lookup({5});
    check(lease && lease->owner == ServerID{1} && lease->epoch == 1,
          "authority lease initialized");
    check(route && route->owner == ServerID{1} && route->epoch == 1,
          "directory mirrors authority lease");

    const auto initial_authority_page = authority.list_leases_after({}, 16);
    check(initial_authority_page.has_value(), "read initial authority revision");
    const auto initial_authority_revision = initial_authority_page
        ? initial_authority_page->revision : 0;
    check(authority.assign({5}, {1}), "same-owner authority assignment is idempotent");
    check(authority.list_leases_after({}, 16)->revision == initial_authority_revision,
          "idempotent assignment does not advance authority revision");
    check(authority.is_revision_current(initial_authority_revision),
          "current authority revision passes the point-in-time fence");
    check(!authority.assign({7}, {0}), "invalid authority assignment rejected");
    check(authority.list_leases_after({}, 16)->revision == initial_authority_revision,
          "rejected assignment does not advance authority revision");
    check(authority.is_revision_current(initial_authority_revision),
          "rejected mutations preserve the current revision fence");
    check(migration.is_authority({5}, {1}, 1), "source authority accepted");
    check(!migration.is_authority({5}, {2}, 1), "non-owner rejected");

    check(!migration.begin_migration({5}, {2}, {1}, 1), "wrong source rejected");
    check(!migration.begin_migration({5}, {1}, {2}, 2), "stale epoch rejected");
    check(migration.begin_migration({5}, {1}, {2}, 1), "begin migration");
    check(migration.is_authority({5}, {1}, 1),
          "source remains authority while route is migrating");
    check(!migration.is_authority({5}, {2}, 2), "target not authority before commit");

    check(directory.set_server_availability({2}, ServerAvailability::Offline),
          "target goes offline during handoff");
    check(!migration.commit_migration({5}, {1}, {2}, 1),
          "commit blocked when reserved target goes offline");
    lease = authority.lease({5});
    route = migration.lookup({5});
    check(lease && lease->owner == ServerID{1} && lease->epoch == 1,
          "failed preflight does not transfer authority");
    check(route && route->owner == ServerID{1} &&
          route->status == RegionRouteStatus::Migrating,
          "failed preflight keeps route staged");

    check(directory.set_server_availability({2}, ServerAvailability::Online),
          "target returns online");
    check(migration.commit_migration({5}, {1}, {2}, 1), "commit migration");
    lease = authority.lease({5});
    route = migration.lookup({5});
    check(lease && lease->owner == ServerID{2} && lease->epoch == 2,
          "authority transferred with next epoch");
    check(route && route->owner == ServerID{2} && route->epoch == 2 &&
          route->status == RegionRouteStatus::Active,
          "directory published matching new owner and epoch");

    const auto transferred_authority_page = authority.list_leases_after({}, 16);
    check(transferred_authority_page &&
          transferred_authority_page->revision == initial_authority_revision + 1,
          "successful authority transfer advances registry revision exactly once");
    check(!authority.is_revision_current(initial_authority_revision),
          "successful authority transfer invalidates the previous revision fence");
    check(transferred_authority_page &&
          authority.is_revision_current(transferred_authority_page->revision),
          "latest authority revision passes the point-in-time fence");
    check(!authority.transfer({5}, {1}, 1, {2}),
          "stale authority transfer is rejected");
    check(authority.list_leases_after({}, 16)->revision ==
              initial_authority_revision + 1,
          "rejected transfer does not advance authority revision");
    check(!migration.is_authority({5}, {1}, 1), "old owner fenced");
    check(migration.is_authority({5}, {2}, 2), "new owner accepted");
    check(!migration.commit_migration({5}, {1}, {2}, 1),
          "duplicate stale commit rejected");

    check(migration.begin_migration({5}, {2}, {1}, 2), "begin second migration");
    check(migration.abort_migration({5}, {2}, 2), "abort second migration");
    check(migration.is_authority({5}, {2}, 2),
          "abort preserves current authority and epoch");

    check(migration.begin_migration({5}, {2}, {1}, 2),
          "begin migration while target is online");
    check(directory.set_server_availability({1}, ServerAvailability::Draining),
          "reserved target enters draining state");
    check(migration.commit_migration({5}, {2}, {1}, 2),
          "reserved draining target can complete migration");
    check(migration.is_authority({5}, {1}, 3), "draining target becomes authority");

    // The previous scenario intentionally left server 1 draining. Restore it before
    // using it as a new region owner and migration source in this independent recovery test.
    check(directory.set_server_availability({1}, ServerAvailability::Online),
          "restore source availability for recovery test");

    // Simulate a process crash after the shared authority CAS succeeds but before
    // this process publishes its local route. Recovery must trust the newer lease.
    check(migration.assign_region({6}, {1}), "assign recovery test region");
    check(migration.begin_migration({6}, {1}, {2}, 1),
          "begin recovery test migration");
    check(authority.transfer({6}, {1}, 1, {2}),
          "simulate authority CAS before local route publication");
    route = migration.lookup({6});
    check(route && route->owner == ServerID{1} &&
          route->status == RegionRouteStatus::Migrating,
          "local route remains stale before reconciliation");
    check(migration.reconcile_region({6}), "reconcile route from authority lease");
    route = migration.lookup({6});
    check(route && route->owner == ServerID{2} && route->epoch == 2 &&
          route->status == RegionRouteStatus::Active,
          "reconciliation publishes authoritative owner and epoch");
    check(!directory.reconcile_authority({6}, {1}, 1),
          "stale route update cannot roll back authority epoch");
    check(!directory.reconcile_authority({6}, {1}, 2),
          "same-epoch conflicting owner is rejected");
    check(migration.is_authority({6}, {2}, 2),
          "reconciled target is authoritative");

    // A restarted process may reconcile a valid lease before its owner reconnects.
    // Preserve the lease but keep routing unavailable until that server is online.
    WorldRegionDirectory restarted_directory;
    RegionMigrationCoordinator restarted_migration(authority, restarted_directory);
    check(restarted_directory.register_server({1}), "register offline lease owner");
    check(restarted_directory.register_server({2}), "register other server in restarted directory");
    check(restarted_directory.set_server_availability({1}, ServerAvailability::Offline),
          "mark lease owner offline during startup recovery");
    check(restarted_migration.reconcile_region({5}),
          "reconcile authoritative lease with offline owner");
    route = restarted_migration.lookup({5});
    check(route && route->owner == ServerID{1} && route->epoch == 3 &&
          route->status == RegionRouteStatus::Unavailable,
          "offline lease owner is preserved but route is unavailable");
    check(!restarted_migration.is_authority({5}, {1}, 3),
          "offline owner cannot serve as active authority");
    check(restarted_directory.set_server_availability({1}, ServerAvailability::Online),
          "lease owner reconnects");
    route = restarted_migration.lookup({5});
    check(route && route->owner == ServerID{1} && route->epoch == 3 &&
          route->status == RegionRouteStatus::Active,
          "route becomes active when preserved lease owner returns");
    check(restarted_migration.is_authority({5}, {1}, 3),
          "recovered lease owner regains serving authority");

    // Keyset pagination is bounded, ordered, and reports invalid leases without
    // stalling the cursor for the remainder of the registry.
    RegionAuthority paged_authority;
    WorldRegionDirectory paged_directory;
    RegionMigrationCoordinator paged_migration(paged_authority, paged_directory);
    check(paged_directory.register_server({1}), "register paged lease owner");
    check(paged_directory.set_server_availability({1}, ServerAvailability::Offline),
          "paged lease owner starts offline");
    check(paged_authority.assign({50}, {1}), "insert paged lease 50");
    check(paged_authority.assign({10}, {1}), "insert paged lease 10");
    check(paged_authority.assign({40}, {99}), "insert paged lease with unknown owner");
    check(paged_authority.assign({20}, {1}), "insert paged lease 20");
    check(paged_authority.assign({30}, {1}), "insert paged lease 30");
    check(!paged_authority.list_leases_after({}, 0), "reject zero page limit");
    check(!paged_authority.list_leases_after({}, kMaxRegionAuthorityPageSize + 1),
          "reject page limit above hard cap");
    auto first_page = paged_migration.reconcile_page({}, 2);
    check(first_page && first_page->processed == 2 && first_page->reconciled == 2 &&
          first_page->has_more && first_page->next_after == RegionID{20},
          "first page reconciles two ordered leases");
    auto second_page = paged_migration.reconcile_page(first_page->next_after, 2);
    check(second_page && second_page->processed == 2 && second_page->reconciled == 1 &&
          second_page->rejected_regions.size() == 1 &&
          second_page->rejected_regions.front() == RegionID{40} &&
          second_page->has_more && second_page->next_after == RegionID{40},
          "second page reports unknown owner and advances cursor");
    auto third_page = paged_migration.reconcile_page(second_page->next_after, 2);
    check(third_page && third_page->processed == 1 && third_page->reconciled == 1 &&
          !third_page->has_more && third_page->next_after == RegionID{50},
          "final page completes ordered reconciliation");
    route = paged_migration.lookup({10});
    check(route && route->owner == ServerID{1} && route->status == RegionRouteStatus::Unavailable,
          "paged reconciliation preserves offline owner as unavailable");
    check(paged_migration.lookup({40}) == std::nullopt,
          "unknown-owner lease is not published to local routing");

    // A revision can change after the page snapshot is read but while local routes
    // are being applied. The page itself must report that race, even when more pages
    // remain and the bootstrap has not reached its terminal revision fence.
    FixedPageAuthorityStore changed_during_page;
    changed_during_page.page.revision = 8;
    changed_during_page.page.leases = {
        {RegionID{8}, RegionLease{ServerID{8}, 1}}
    };
    changed_during_page.page.next_after = RegionID{8};
    changed_during_page.page.has_more = true;
    changed_during_page.invalidate_after_first_revision_check = true;
    WorldRegionDirectory changed_during_page_directory;
    check(changed_during_page_directory.register_server({8}),
          "register owner for mid-page revision race");
    RegionMigrationCoordinator changed_during_page_migration(
        changed_during_page, changed_during_page_directory);
    const auto changed_during_page_result =
        changed_during_page_migration.reconcile_page({}, 1);
    check(changed_during_page_result && changed_during_page_result->authority_changed &&
          changed_during_page_result->processed == 1,
          "revision drift during page application is surfaced immediately");
    check(changed_during_page_directory.region_count() == 1,
          "page application may be partial but is explicitly invalidated for full retry");

    // A revision race during page application must fail the bootstrap closed,
    // even if the page's local route was already applied. A fresh full pass must
    // then be able to reconcile that partial local state and reopen admission.
    FixedPageAuthorityStore mid_page_bootstrap_store;
    mid_page_bootstrap_store.page.revision = 9;
    mid_page_bootstrap_store.page.leases = {
        {RegionID{9}, RegionLease{ServerID{9}, 1}}
    };
    mid_page_bootstrap_store.page.next_after = RegionID{9};
    mid_page_bootstrap_store.invalidate_after_first_revision_check = true;
    WorldRegionDirectory mid_page_bootstrap_directory;
    check(mid_page_bootstrap_directory.register_server({9}),
          "register mid-page bootstrap owner");
    RegionMigrationCoordinator mid_page_bootstrap_migration(
        mid_page_bootstrap_store, mid_page_bootstrap_directory);
    RegionRoutingBootstrap mid_page_bootstrap(mid_page_bootstrap_migration);
    RegionRoutingAdmissionGate mid_page_bootstrap_gate(
        mid_page_bootstrap, mid_page_bootstrap_migration);
    mid_page_bootstrap.start();
    const auto& mid_page_failed = mid_page_bootstrap.advance();
    check(mid_page_failed.state == RegionRoutingBootstrapState::Failed &&
          mid_page_failed.failure == RegionRoutingBootstrapFailure::AuthorityChanged,
          "mid-page revision drift fails bootstrap closed");
    check(mid_page_bootstrap_directory.region_count() == 1 &&
          !mid_page_bootstrap_gate.can_serve_region({9}, {9}, 1),
          "partially applied mid-page route remains unavailable for serving");
    mid_page_bootstrap_store.invalidate_after_first_revision_check = false;
    mid_page_bootstrap.start();
    check(mid_page_bootstrap.advance().ready(),
          "fresh full pass recovers from partially applied mid-page route");
    check(mid_page_bootstrap_gate.can_serve_region({9}, {9}, 1),
          "admission opens only after the stable retry completes");

    // Startup routing admission remains closed until every bounded page is reconciled.
    RegionAuthority bootstrap_authority;
    WorldRegionDirectory bootstrap_directory;
    RegionMigrationCoordinator bootstrap_migration(bootstrap_authority, bootstrap_directory);
    check(bootstrap_directory.register_server({7}), "register bootstrap owner");
    check(bootstrap_authority.assign({11}, {7}), "insert bootstrap lease 11");
    check(bootstrap_authority.assign({12}, {7}), "insert bootstrap lease 12");
    check(bootstrap_authority.assign({13}, {7}), "insert bootstrap lease 13");
    RegionRoutingBootstrapConfig bootstrap_config;
    bootstrap_config.page_size = 1;
    bootstrap_config.max_pages_per_advance = 1;
    RegionRoutingBootstrap bootstrap(bootstrap_migration, bootstrap_config);
    check(!bootstrap.status().ready(), "bootstrap is not ready before start");
    bootstrap.start();
    check(bootstrap.status().state == RegionRoutingBootstrapState::Reconciling,
          "bootstrap enters reconciling state");
    const auto& bootstrap_first = bootstrap.advance();
    check(!bootstrap_first.ready() && bootstrap_first.leases_processed == 1 &&
          bootstrap_first.pages_processed == 1,
          "one advance processes only its configured page budget");
    const auto& bootstrap_second = bootstrap.advance();
    check(!bootstrap_second.ready() && bootstrap_second.leases_processed == 2,
          "bootstrap remains closed while pages remain");
    const auto& bootstrap_final = bootstrap.advance();
    check(bootstrap_final.ready() &&
          bootstrap_final.state == RegionRoutingBootstrapState::Ready &&
          bootstrap_final.leases_processed == 3 &&
          bootstrap_final.leases_reconciled == 3 &&
          bootstrap_final.rejected_leases == 0,
          "bootstrap opens readiness only after full successful scan");
    check(bootstrap.advance().ready(), "ready bootstrap remains ready");

    // A registry-wide revision binds all pages in one bootstrap pass. A mutation
    // between pages invalidates the pass and keeps startup admission closed.
    RegionAuthority changing_authority;
    WorldRegionDirectory changing_directory;
    RegionMigrationCoordinator changing_migration(changing_authority, changing_directory);
    check(changing_directory.register_server({17}), "register initial changing-scan owner");
    check(changing_directory.register_server({18}), "register replacement changing-scan owner");
    check(changing_authority.assign({41}, {17}), "insert changing-scan lease 41");
    check(changing_authority.assign({42}, {17}), "insert changing-scan lease 42");
    RegionRoutingBootstrapConfig changing_config;
    changing_config.page_size = 1;
    changing_config.max_pages_per_advance = 1;
    RegionRoutingBootstrap changing_bootstrap(changing_migration, changing_config);
    RegionRoutingAdmissionGate changing_admission_gate(changing_bootstrap, changing_migration);
    changing_bootstrap.start();
    check(!changing_bootstrap.advance().ready(),
          "first changing-scan page leaves bootstrap reconciling");
    check(!changing_admission_gate.can_serve_region({41}, {17}, 1),
          "partially reconciled route remains closed during bootstrap");
    check(changing_authority.transfer({41}, {17}, 1, {18}),
          "change an already-scanned lease during pagination");
    check(changing_authority.assign({40}, {17}),
          "insert a new lease behind the active pagination cursor");
    const auto& changed_pass = changing_bootstrap.advance();
    check(changed_pass.state == RegionRoutingBootstrapState::Failed &&
          changed_pass.failure == RegionRoutingBootstrapFailure::AuthorityChanged &&
          !changed_pass.ready(),
          "registry mutation between pages invalidates the bootstrap pass");
    check(!changing_admission_gate.can_serve_region({41}, {17}, 1) &&
          !changing_admission_gate.can_serve_region({41}, {18}, 2),
          "failed revision-fenced pass cannot admit either stale or new owner");
    auto changing_route = changing_migration.lookup({41});
    check(changing_route && changing_route->owner == ServerID{17} &&
          changing_route->epoch == 1,
          "invalidated pass does not pretend its earlier route is current");
    check(changing_migration.lookup({40}) == std::nullopt,
          "invalidated pass does not claim to have discovered a behind-cursor lease");
    check(changing_migration.lookup({42}) == std::nullopt,
          "page from a changed authority revision is rejected before route mutation");
    changing_bootstrap.start();
    check(!changing_bootstrap.advance().ready(),
          "fresh pass begins from the first key after registry mutation");
    check(!changing_bootstrap.advance().ready(),
          "fresh pass remains active while pages remain");
    check(changing_bootstrap.advance().ready(),
          "fresh pass completes against one stable registry revision");
    check(changing_admission_gate.can_serve_region({41}, {18}, 2) &&
          !changing_admission_gate.can_serve_region({41}, {17}, 1),
          "admission opens only for the reconciled owner after a fresh stable pass");
    changing_route = changing_migration.lookup({41});
    check(changing_route && changing_route->owner == ServerID{18} &&
          changing_route->epoch == 2,
          "fresh full pass converges route to latest authority lease");
    const auto inserted_route = changing_migration.lookup({40});
    check(inserted_route && inserted_route->owner == ServerID{17} &&
          inserted_route->epoch == 1,
          "fresh full pass discovers a lease inserted behind the prior cursor");

    // Unknown owners fail the gate after the scan and are exposed in a bounded sample.
    RegionAuthority rejected_authority;
    WorldRegionDirectory rejected_directory;
    RegionMigrationCoordinator rejected_migration(rejected_authority, rejected_directory);
    check(rejected_directory.register_server({8}), "register valid bootstrap owner");
    check(rejected_authority.assign({21}, {8}), "insert valid lease before invalid owner");
    check(rejected_authority.assign({22}, {99}), "insert lease with unknown owner");
    RegionRoutingBootstrapConfig rejected_config;
    rejected_config.page_size = 2;
    rejected_config.max_pages_per_advance = 2;
    rejected_config.max_rejected_region_samples = 1;
    RegionRoutingBootstrap rejected_bootstrap(rejected_migration, rejected_config);
    rejected_bootstrap.start();
    const auto& rejected_status = rejected_bootstrap.advance();
    check(rejected_status.state == RegionRoutingBootstrapState::Failed &&
          rejected_status.failure == RegionRoutingBootstrapFailure::RejectedLease &&
          !rejected_status.ready(),
          "unknown owner keeps startup readiness fail-closed");
    check(rejected_status.leases_processed == 2 &&
          rejected_status.leases_reconciled == 1 &&
          rejected_status.rejected_leases == 1 &&
          rejected_status.rejected_region_samples.size() == 1 &&
          rejected_status.rejected_region_samples.front() == RegionID{22},
          "bootstrap reports rejected lease diagnostics");

    // A failed pass can be retried after the host repairs the missing owner.
    // start() must clear the prior failure and all per-pass diagnostics.
    check(rejected_directory.register_server({99}),
          "register previously unknown authority owner");
    rejected_bootstrap.start();
    check(rejected_bootstrap.status().state == RegionRoutingBootstrapState::Reconciling &&
          rejected_bootstrap.status().failure == RegionRoutingBootstrapFailure::None &&
          rejected_bootstrap.status().next_after == RegionID{} &&
          rejected_bootstrap.status().pages_processed == 0 &&
          rejected_bootstrap.status().leases_processed == 0 &&
          rejected_bootstrap.status().leases_reconciled == 0 &&
          rejected_bootstrap.status().rejected_leases == 0 &&
          rejected_bootstrap.status().rejected_region_samples.empty(),
          "restart clears failed-pass state and diagnostics");
    const auto& retried_rejected_status = rejected_bootstrap.advance();
    check(retried_rejected_status.ready() &&
          retried_rejected_status.failure == RegionRoutingBootstrapFailure::None &&
          retried_rejected_status.leases_processed == 2 &&
          retried_rejected_status.leases_reconciled == 2 &&
          retried_rejected_status.rejected_leases == 0 &&
          retried_rejected_status.rejected_region_samples.empty(),
          "restarted bootstrap converges after rejected owner is registered");
    const auto repaired_route = rejected_migration.lookup({22});
    check(repaired_route && repaired_route->owner == ServerID{99} &&
          repaired_route->epoch == 1,
          "retry publishes lease that failed in the previous pass");

    // An empty authority registry is a valid, immediately completed scan.
    RegionAuthority empty_authority;
    WorldRegionDirectory empty_directory;
    RegionMigrationCoordinator empty_migration(empty_authority, empty_directory);
    RegionRoutingBootstrap empty_bootstrap(empty_migration);
    empty_bootstrap.start();
    check(empty_bootstrap.advance().ready(),
          "empty authority registry completes bootstrap successfully");

    // A registry mutation after the terminal page but before Ready publication must
    // invalidate the pass even though there was no subsequent page to compare.
    FixedPageAuthorityStore changed_after_terminal_page;
    changed_after_terminal_page.page.leases = {
        {RegionID{61}, RegionLease{ServerID{61}, 1}}
    };
    changed_after_terminal_page.page.next_after = RegionID{61};
    changed_after_terminal_page.page.revision = 7;
    WorldRegionDirectory changed_after_terminal_directory;
    check(changed_after_terminal_directory.register_server({61}),
          "register terminal-page revision test owner");
    RegionMigrationCoordinator changed_after_terminal_migration(
        changed_after_terminal_page, changed_after_terminal_directory);
    RegionRoutingBootstrap changed_after_terminal_bootstrap(changed_after_terminal_migration);
    changed_after_terminal_bootstrap.start();
    changed_after_terminal_page.revision_current = false;
    const auto& changed_after_terminal_status = changed_after_terminal_bootstrap.advance();
    check(changed_after_terminal_status.state == RegionRoutingBootstrapState::Failed &&
          changed_after_terminal_status.failure == RegionRoutingBootstrapFailure::AuthorityChanged,
          "revision change after final page prevents Ready publication");

    changed_after_terminal_page.revision_current = true;
    changed_after_terminal_bootstrap.start();
    const auto& recovered_terminal_status = changed_after_terminal_bootstrap.advance();
    check(recovered_terminal_status.ready() &&
          recovered_terminal_status.failure == RegionRoutingBootstrapFailure::None,
          "fresh stable scan recovers after terminal-page authority revision change");

    // An empty terminal page is still revision-fenced: a lease inserted after
    // the empty read must not let a process publish Ready from an obsolete view.
    FixedPageAuthorityStore changed_after_empty_page;
    changed_after_empty_page.page.revision = 12;
    changed_after_empty_page.revision_current = false;
    WorldRegionDirectory changed_after_empty_directory;
    RegionMigrationCoordinator changed_after_empty_migration(
        changed_after_empty_page, changed_after_empty_directory);
    RegionRoutingBootstrap changed_after_empty_bootstrap(changed_after_empty_migration);
    changed_after_empty_bootstrap.start();
    const auto& changed_after_empty_status = changed_after_empty_bootstrap.advance();
    check(changed_after_empty_status.state == RegionRoutingBootstrapState::Failed &&
          changed_after_empty_status.failure == RegionRoutingBootstrapFailure::AuthorityChanged &&
          !changed_after_empty_status.ready(),
          "revision change after empty terminal page prevents Ready publication");

    // An empty scan invalidated by a concurrent first lease must recover from a
    // fresh pass and discover the newly-created region rather than reusing the old cursor.
    FixedPageAuthorityStore recovered_empty_page;
    recovered_empty_page.page.revision = 20;
    recovered_empty_page.revision_current = false;
    WorldRegionDirectory recovered_empty_directory;
    check(recovered_empty_directory.register_server({62}),
          "register owner for empty-page recovery test");
    RegionMigrationCoordinator recovered_empty_migration(
        recovered_empty_page, recovered_empty_directory);
    RegionRoutingBootstrap recovered_empty_bootstrap(recovered_empty_migration);
    recovered_empty_bootstrap.start();
    const auto& invalidated_empty_status = recovered_empty_bootstrap.advance();
    check(invalidated_empty_status.state == RegionRoutingBootstrapState::Failed &&
          invalidated_empty_status.failure == RegionRoutingBootstrapFailure::AuthorityChanged,
          "concurrent first lease invalidates the initial empty scan");

    recovered_empty_page.page.leases = {
        {RegionID{62}, RegionLease{ServerID{62}, 1}}
    };
    recovered_empty_page.page.next_after = RegionID{62};
    recovered_empty_page.page.revision = 21;
    recovered_empty_page.revision_current = true;
    recovered_empty_bootstrap.start();
    const auto& recovered_empty_status = recovered_empty_bootstrap.advance();
    check(recovered_empty_status.ready() &&
          recovered_empty_status.failure == RegionRoutingBootstrapFailure::None &&
          recovered_empty_status.leases_processed == 1 &&
          recovered_empty_status.leases_reconciled == 1,
          "fresh scan recovers and discovers the lease inserted after an empty-page race");
    const auto recovered_empty_route = recovered_empty_migration.lookup({62});
    check(recovered_empty_route && recovered_empty_route->owner == ServerID{62} &&
          recovered_empty_route->epoch == 1 &&
          recovered_empty_route->status == RegionRouteStatus::Active,
          "empty-page recovery publishes the newly authoritative route");

    // The host-facing admission helper fails closed until bootstrap completes,
    // and rejects stale epochs, non-owners, migrating routes and offline owners.
    RegionAuthority admission_authority;
    WorldRegionDirectory admission_directory;
    RegionMigrationCoordinator admission_migration(admission_authority, admission_directory);
    check(admission_directory.register_server({31}), "register admission owner");
    check(admission_directory.register_server({32}), "register admission peer");
    check(admission_migration.assign_region({301}, {31}), "assign admission test region");
    check(admission_migration.assign_region({302}, {31}),
          "assign second admission region for bounded rescan");
    RegionRoutingBootstrapConfig admission_config;
    admission_config.page_size = 1;
    admission_config.max_pages_per_advance = 1;
    RegionRoutingBootstrap admission_bootstrap(admission_migration, admission_config);
    RegionRoutingAdmissionGate admission_gate(admission_bootstrap, admission_migration);
    check(!admission_gate.can_serve_region({301}, {31}, 1),
          "admission remains closed before bootstrap starts");
    admission_bootstrap.start();
    check(!admission_gate.can_serve_region({301}, {31}, 1),
          "admission remains closed while bootstrap is reconciling");
    check(!admission_bootstrap.advance().ready(),
          "initial bootstrap remains bounded after its first page");
    check(!admission_gate.can_serve_region({301}, {31}, 1),
          "admission remains closed between initial bootstrap pages");
    check(admission_bootstrap.advance().ready(), "admission bootstrap completes");
    check(admission_gate.can_serve_region({301}, {31}, 1),
          "ready owner with current epoch may serve region");
    admission_bootstrap.start();
    check(!admission_gate.can_serve_region({301}, {31}, 1),
          "restarting reconciliation immediately closes previously ready admission");
    check(!admission_bootstrap.advance().ready(),
          "rescan remains bounded after its first page");
    check(!admission_gate.can_serve_region({301}, {31}, 1),
          "previously admitted route stays closed between rescan pages");
    check(admission_bootstrap.advance().ready(),
          "rescan reopens readiness only after its complete successful pass");
    check(admission_gate.can_serve_region({301}, {31}, 1),
          "current owner is admitted again after successful rescan");
    check(!admission_gate.can_serve_region({301}, {32}, 1),
          "non-owner cannot serve region");
    check(!admission_gate.can_serve_region({301}, {31}, 2),
          "stale or future epoch cannot serve region");
    check(admission_migration.begin_migration({301}, {31}, {32}, 1),
          "begin migration for admission gate test");
    check(!admission_gate.can_serve_region({301}, {31}, 1),
          "migrating route is not admitted for serving");
    check(admission_migration.abort_migration({301}, {31}, 1),
          "abort admission gate migration");
    check(admission_directory.set_server_availability({31}, ServerAvailability::Offline),
          "take admission owner offline");
    check(!admission_gate.can_serve_region({301}, {31}, 1),
          "offline owner cannot serve region");
    RegionAuthority failed_admission_authority;
    WorldRegionDirectory failed_admission_directory;
    RegionMigrationCoordinator failed_admission_migration(failed_admission_authority,
                                                            failed_admission_directory);
    check(failed_admission_directory.register_server({8}),
          "register owner for isolated failed admission test");
    check(failed_admission_authority.assign({21}, {8}),
          "insert valid lease for isolated failed admission test");
    check(failed_admission_authority.assign({22}, {99}),
          "insert unresolved lease for isolated failed admission test");
    RegionRoutingBootstrap failed_admission_bootstrap(failed_admission_migration,
                                                        rejected_config);
    failed_admission_bootstrap.start();
    check(failed_admission_bootstrap.advance().state == RegionRoutingBootstrapState::Failed,
          "failed admission bootstrap remains failed");
    RegionRoutingAdmissionGate failed_admission_gate(failed_admission_bootstrap,
                                                       failed_admission_migration);
    check(!failed_admission_gate.can_serve_region({21}, {8}, 1),
          "failed bootstrap never opens region admission");

    // Mutation commits re-check the authoritative lease immediately before the
    // synchronous callback and pass the exact epoch to the storage commit boundary.
    RegionAuthority mutation_authority;
    WorldRegionDirectory mutation_directory;
    RegionMigrationCoordinator mutation_migration(mutation_authority, mutation_directory);
    check(mutation_directory.register_server({41}), "register mutation owner");
    check(mutation_directory.register_server({42}), "register mutation successor");
    check(mutation_migration.assign_region({401}, {41}), "assign mutation test region");
    RegionRoutingBootstrap mutation_bootstrap(mutation_migration);
    mutation_bootstrap.start();
    check(mutation_bootstrap.advance().ready(), "mutation bootstrap completes");
    RegionRoutingAdmissionGate mutation_gate(mutation_bootstrap, mutation_migration);
    std::uint64_t committed_epoch = 0;
    check(mutation_gate.commit_if_authoritative({401}, {41}, 1,
          [&](RegionID region, ServerID owner, std::uint64_t epoch) {
              committed_epoch = epoch;
              return region == RegionID{401} && owner == ServerID{41};
          }), "current owner may enter synchronous mutation commit");
    check(committed_epoch == 1, "mutation callback receives ownership epoch");
    check(!mutation_gate.commit_if_authoritative({401}, {41}, 2,
          [](RegionID, ServerID, std::uint64_t) { return true; }),
          "stale or future epoch never reaches mutation callback");
    bool mutation_called = false;
    check(mutation_migration.begin_migration({401}, {41}, {42}, 1),
          "begin mutation test migration");
    check(!mutation_gate.commit_if_authoritative({401}, {41}, 1,
          [&](RegionID, ServerID, std::uint64_t) {
              mutation_called = true;
              return true;
          }), "migration staging closes new mutation commits");
    check(!mutation_called, "rejected mutation callback is not invoked");
    check(mutation_migration.abort_migration({401}, {41}, 1),
          "abort mutation test migration");
    check(mutation_authority.transfer({401}, {41}, 1, {42}),
          "simulate authority CAS before local route reconciliation");
    mutation_called = false;
    check(!mutation_gate.commit_if_authoritative({401}, {41}, 1,
          [&](RegionID, ServerID, std::uint64_t) {
              mutation_called = true;
              return true;
          }), "authority lease change fences stale local owner");
    check(!mutation_called, "stale owner callback is not invoked after authority CAS");
    check(!mutation_gate.can_serve_region({401}, {41}, 1),
          "stale local route cannot serve after authority CAS");
    check(!mutation_gate.can_serve_region({401}, {42}, 2),
          "new authority cannot serve until its local route is reconciled");
    check(mutation_migration.reconcile_region({401}),
          "reconcile local route after out-of-band authority transfer");
    check(!mutation_gate.can_serve_region({401}, {41}, 1),
          "old owner remains fenced after route reconciliation");
    check(mutation_gate.can_serve_region({401}, {42}, 2),
          "new owner can serve after matching route reconciliation");


    // Malformed keyset pages must be rejected before any route is applied. A
    // non-advancing cursor with has_more=true loops startup forever; unordered
    // keys can skip regions when the caller resumes from the returned cursor.
    FixedPageAuthorityStore malformed_page_store;
    WorldRegionDirectory malformed_page_directory;
    RegionMigrationCoordinator malformed_page_migration(malformed_page_store,
                                                           malformed_page_directory);
    check(malformed_page_directory.register_server({1}), "register malformed-page owner");
    malformed_page_store.page.leases = {
        {RegionID{10}, RegionLease{ServerID{1}, 1}},
        {RegionID{9}, RegionLease{ServerID{1}, 1}}
    };
    malformed_page_store.page.next_after = RegionID{9};
    malformed_page_store.page.has_more = true;
    check(!malformed_page_migration.reconcile_page({}, 2), "out-of-order keyset page rejected");
    check(malformed_page_directory.region_count() == 0, "malformed page applies no partial routes");

    malformed_page_store.page.leases = {
        {RegionID{10}, RegionLease{ServerID{1}, 1}}
    };
    malformed_page_store.page.next_after = RegionID{9};
    check(!malformed_page_migration.reconcile_page({}, 2), "non-advancing keyset cursor rejected");
    check(malformed_page_directory.region_count() == 0, "cursor mismatch applies no route");

    malformed_page_store.page.leases.clear();
    malformed_page_store.page.next_after = {};
    malformed_page_store.page.has_more = true;
    check(!malformed_page_migration.reconcile_page({}, 2), "empty page claiming more records rejected");

    malformed_page_store.page.has_more = false;
    malformed_page_store.page.next_after = RegionID{10};
    check(!malformed_page_migration.reconcile_page(RegionID{5}, 2),
          "empty terminal page cannot advance cursor without records");
    check(malformed_page_directory.region_count() == 0,
          "empty terminal cursor mismatch applies no route");
    malformed_page_store.page.next_after = {};
    malformed_page_store.page.leases = {
        {RegionID{10}, RegionLease{ServerID{0}, 1}}
    };
    malformed_page_store.page.next_after = RegionID{10};
    check(!malformed_page_migration.reconcile_page({}, 2), "zero-owner lease rejected as malformed page");
    check(malformed_page_directory.region_count() == 0, "invalid lease page applies no routes");

    // Initial lease assignment can also commit while its acknowledgement is lost.
    RegionAuthority assigned_authority;
    CommitThenLoseTransferAcknowledgementStore uncertain_assignment_store(assigned_authority);
    WorldRegionDirectory uncertain_assignment_directory;
    RegionMigrationCoordinator uncertain_assignment_migration(
        uncertain_assignment_store, uncertain_assignment_directory);
    check(uncertain_assignment_directory.register_server({49}),
          "register owner for lost assignment acknowledgement");
    uncertain_assignment_store.lose_next_assign_acknowledgement = true;
    check(uncertain_assignment_migration.assign_region({490}, {49}),
          "committed initial lease is recognized after assignment acknowledgement loss");
    const auto uncertain_assignment_lease = assigned_authority.lease({490});
    const auto uncertain_assignment_route = uncertain_assignment_migration.lookup({490});
    check(uncertain_assignment_lease && uncertain_assignment_lease->owner == ServerID{49} &&
          uncertain_assignment_lease->epoch == 1,
          "authoritative store retains the committed initial lease");
    check(uncertain_assignment_route && uncertain_assignment_route->owner == ServerID{49} &&
          uncertain_assignment_route->epoch == 1 &&
          uncertain_assignment_route->status == RegionRouteStatus::Active,
          "lost assignment acknowledgement recovery publishes the durable route");

    // Existing local routes must not block assignment-time reconciliation of a
    // durable lease after restart. A newer durable owner wins, but this is not a
    // successful request to create the original epoch-1 assignment.
    RegionAuthority stale_route_authority;
    WorldRegionDirectory stale_route_directory;
    RegionMigrationCoordinator stale_route_migration(
        stale_route_authority, stale_route_directory);
    check(stale_route_directory.register_server({61}), "register stale-route owner");
    check(stale_route_directory.register_server({62}), "register original durable lease owner");
    check(stale_route_directory.register_server({65}), "register advanced durable lease owner");
    check(stale_route_directory.assign_region({610}, {61}, 1),
          "seed stale process-local route");
    check(stale_route_authority.assign({610}, {62}),
          "create durable lease for another owner");
    check(stale_route_authority.transfer({610}, {62}, 1, {65}),
          "advance durable lease epoch");
    check(!stale_route_migration.assign_region({610}, {62}),
          "newer durable lease is not reported as initial assignment success");
    const auto repaired_stale_route = stale_route_migration.lookup({610});
    check(repaired_stale_route && repaired_stale_route->owner == ServerID{65} &&
          repaired_stale_route->epoch == 2 &&
          repaired_stale_route->status == RegionRouteStatus::Active,
          "existing stale route is repaired from durable authority before assignment preflight");

    // A matching epoch-1 lease also clears stale local migration state on retry.
    RegionAuthority retry_authority;
    WorldRegionDirectory retry_directory;
    RegionMigrationCoordinator retry_migration(retry_authority, retry_directory);
    check(retry_directory.register_server({63}), "register idempotent retry owner");
    check(retry_directory.register_server({64}), "register idempotent retry target");
    check(retry_authority.assign({630}, {63}), "create durable lease for retry");
    check(retry_directory.assign_region({630}, {63}, 1), "seed retry route");
    check(retry_directory.begin_migration({630}, {63}, {64}, 1),
          "leave retry route in migrating state");
    check(retry_migration.assign_region({630}, {63}),
          "matching durable assignment reconciles stale migration state");
    const auto repaired_retry_route = retry_migration.lookup({630});
    check(repaired_retry_route && repaired_retry_route->owner == ServerID{63} &&
          repaired_retry_route->epoch == 1 &&
          repaired_retry_route->status == RegionRouteStatus::Active,
          "matching durable assignment restores active local route");

    // A durable transfer may commit while its acknowledgement is lost. The
    // coordinator must resolve the outcome from the shared authority store.
    RegionAuthority acknowledged_authority;
    CommitThenLoseTransferAcknowledgementStore uncertain_authority(acknowledged_authority);
    WorldRegionDirectory uncertain_directory;
    RegionMigrationCoordinator uncertain_migration(uncertain_authority, uncertain_directory);
    check(uncertain_directory.register_server({51}), "register uncertain-transfer source");
    check(uncertain_directory.register_server({52}), "register uncertain-transfer target");
    check(uncertain_migration.assign_region({510}, {51}),
          "assign region for lost transfer acknowledgement");
    check(uncertain_migration.begin_migration({510}, {51}, {52}, 1),
          "begin migration before lost acknowledgement");
    uncertain_authority.lose_next_transfer_acknowledgement = true;
    check(uncertain_migration.commit_migration({510}, {51}, {52}, 1),
          "committed transfer is recognized after acknowledgement loss");
    const auto uncertain_lease = acknowledged_authority.lease({510});
    const auto uncertain_route = uncertain_migration.lookup({510});
    check(uncertain_lease && uncertain_lease->owner == ServerID{52} &&
          uncertain_lease->epoch == 2,
          "authoritative store retains the committed owner and epoch");
    check(uncertain_route && uncertain_route->owner == ServerID{52} &&
          uncertain_route->epoch == 2 &&
          uncertain_route->status == RegionRouteStatus::Active,
          "lost acknowledgement recovery publishes the durable route");

    // If the mutation acknowledgement and the immediate authoritative read both
    // fail, keep the route fenced in Migrating. A later explicit reconciliation must
    // discover the committed lease and activate only the new owner.
    RegionAuthority delayed_read_authority;
    CommitThenLoseTransferAcknowledgementStore delayed_read_store(delayed_read_authority);
    WorldRegionDirectory delayed_read_directory;
    RegionMigrationCoordinator delayed_read_migration(delayed_read_store, delayed_read_directory);
    check(delayed_read_directory.register_server({71}), "register delayed-read transfer source");
    check(delayed_read_directory.register_server({72}), "register delayed-read transfer target");
    check(delayed_read_migration.assign_region({710}, {71}), "assign delayed-read test region");
    check(delayed_read_migration.begin_migration({710}, {71}, {72}, 1),
          "begin delayed-read migration");
    delayed_read_store.lose_next_transfer_acknowledgement = true;
    delayed_read_store.fail_read_after_lost_transfer = true;
    check(!delayed_read_migration.commit_migration({710}, {71}, {72}, 1),
          "uncertain transfer with unavailable readback is not reported as success");
    const auto fenced_route = delayed_read_migration.lookup({710});
    check(fenced_route && fenced_route->owner == ServerID{71} &&
          fenced_route->epoch == 1 && fenced_route->status == RegionRouteStatus::Migrating,
          "unresolved transfer remains fenced in migrating state");
    check(!delayed_read_migration.is_authority({710}, {71}, 1),
          "old owner cannot serve while transfer outcome is unresolved");
    check(delayed_read_migration.reconcile_region({710}),
          "later authoritative read reconciles the committed transfer");
    const auto recovered_delayed_route = delayed_read_migration.lookup({710});
    check(recovered_delayed_route && recovered_delayed_route->owner == ServerID{72} &&
          recovered_delayed_route->epoch == 2 &&
          recovered_delayed_route->status == RegionRouteStatus::Active,
          "later reconciliation activates the committed target epoch");
    check(delayed_read_migration.is_authority({710}, {72}, 2),
          "only the recovered target is authoritative after reconciliation");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region migration coordinator tests: PASS\n";
    return failures ? 1 : 0;
}
