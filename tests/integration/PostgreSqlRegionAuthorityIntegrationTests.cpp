#include "dwe/world/PostgreSqlRegionAuthorityStore.h"
#include <libpq-fe.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <thread>
using namespace dwe::world;
namespace {
bool check(bool condition, const char* message) {
    if (!condition) std::cerr << "FAIL: " << message << '\n';
    return condition;
}
bool execute_sql(const char* connection_string, const char* sql) {
    PGconn* connection = PQconnectdb(connection_string);
    if (!connection || PQstatus(connection) != CONNECTION_OK) {
        if (connection) PQfinish(connection);
        return false;
    }
    PGresult* result = PQexec(connection, sql);
    const bool ok = result && PQresultStatus(result) == PGRES_COMMAND_OK;
    if (result) PQclear(result);
    PQfinish(connection);
    return ok;
}
}
int main() {
    const char* connection = std::getenv("DWE_POSTGRESQL_TEST_CONNECTION");
    if (!connection || *connection == '\0') {
        std::cerr << "DWE_POSTGRESQL_TEST_CONNECTION is required\n";
        return 2;
    }
    PostgreSqlRegionAuthorityStore store(connection);
    bool ok = true;
    PostgreSqlRegionAuthorityStoreOptions negative_timeout;
    negative_timeout.statement_timeout = std::chrono::milliseconds{-1};
    PostgreSqlRegionAuthorityStore invalid_negative_timeout(connection, negative_timeout);
    ok &= check(!invalid_negative_timeout.is_revision_current(0),
                "negative PostgreSQL timeout option is rejected before connecting");
    PostgreSqlRegionAuthorityStoreOptions oversized_timeout;
    oversized_timeout.lock_timeout = std::chrono::milliseconds{
        static_cast<std::chrono::milliseconds::rep>(std::numeric_limits<int>::max()) + 1};
    PostgreSqlRegionAuthorityStore invalid_oversized_timeout(connection, oversized_timeout);
    ok &= check(!invalid_oversized_timeout.is_revision_current(0),
                "out-of-range PostgreSQL timeout option is rejected before connecting");
    PostgreSqlRegionAuthorityStore unavailable(
        "host=127.0.0.1 port=1 dbname=dwe_connect_timeout_probe");
    ok &= check(!unavailable.is_revision_current(0),
                "unreachable PostgreSQL endpoint fails closed");
    std::string nul_connection = "host=127.0.0.1 port=1";
    nul_connection.push_back('\0');
    nul_connection += "host=localhost";
    PostgreSqlRegionAuthorityStore malformed_connection(std::move(nul_connection));
    ok &= check(!malformed_connection.is_revision_current(0),
                "embedded NUL in connection string is rejected");

    // Hold the registry revision row from a second session. The adapter's
    // configured lock_timeout must bound the wait and fail the mutation closed.
    PGconn* blocker = PQconnectdb(connection);
    bool revision_locked = false;
    if (blocker && PQstatus(blocker) == CONNECTION_OK) {
        PGresult* begin = PQexec(blocker, "BEGIN");
        const bool began = begin && PQresultStatus(begin) == PGRES_COMMAND_OK;
        if (begin) PQclear(begin);
        if (began) {
            PGresult* lock = PQexec(blocker,
                "SELECT revision FROM dwe_region_authority_revision WHERE singleton_id = 1 FOR UPDATE");
            revision_locked = lock && PQresultStatus(lock) == PGRES_TUPLES_OK &&
                             PQntuples(lock) == 1;
            if (lock) PQclear(lock);
        }
    }
    ok &= check(revision_locked, "second PostgreSQL session acquires revision-row lock");
    if (revision_locked) {
        PostgreSqlRegionAuthorityStoreOptions short_timeouts;
        short_timeouts.statement_timeout = std::chrono::milliseconds{5000};
        short_timeouts.lock_timeout = std::chrono::milliseconds{100};
        PostgreSqlRegionAuthorityStore bounded(connection, short_timeouts);
        const auto started = std::chrono::steady_clock::now();
        const bool assigned = bounded.assign(RegionID{999}, ServerID{999});
        const auto elapsed = std::chrono::steady_clock::now() - started;
        ok &= check(!assigned, "mutation fails closed when revision-row lock wait expires");
        ok &= check(elapsed < std::chrono::milliseconds{1500},
                    "configured lock_timeout bounds revision-row lock wait");

        // With lock_timeout disabled, statement_timeout must independently bound
        // the same blocked statement and leave the failed transaction isolated.
        PostgreSqlRegionAuthorityStoreOptions statement_bound;
        statement_bound.statement_timeout = std::chrono::milliseconds{100};
        statement_bound.lock_timeout = std::chrono::milliseconds{0};
        PostgreSqlRegionAuthorityStore statement_bounded(connection, statement_bound);
        const auto statement_started = std::chrono::steady_clock::now();
        const bool statement_assigned =
            statement_bounded.assign(RegionID{998}, ServerID{998});
        const auto statement_elapsed = std::chrono::steady_clock::now() - statement_started;
        ok &= check(!statement_assigned,
                    "mutation fails closed when statement execution timeout expires");
        ok &= check(statement_elapsed < std::chrono::milliseconds{1500},
                    "configured statement_timeout independently bounds blocked SQL");

        PGresult* rollback = PQexec(blocker, "ROLLBACK");
        if (rollback) PQclear(rollback);

        // A timed-out operation must not poison later independent sessions.
        ok &= check(bounded.assign(RegionID{997}, ServerID{997}),
                    "store remains usable after a lock_timeout failure");
        auto lock_timeout_recovery = bounded.lease(RegionID{997});
        ok &= check(lock_timeout_recovery && lock_timeout_recovery->owner == ServerID{997} &&
                    lock_timeout_recovery->epoch == 1,
                    "lock_timeout recovery persists a clean lease");
        ok &= check(statement_bounded.assign(RegionID{998}, ServerID{998}),
                    "store remains usable after a statement_timeout failure");
        auto statement_timeout_recovery = statement_bounded.lease(RegionID{998});
        ok &= check(statement_timeout_recovery &&
                    statement_timeout_recovery->owner == ServerID{998} &&
                    statement_timeout_recovery->epoch == 1,
                    "statement_timeout recovery persists a clean lease");
    }
    if (blocker) PQfinish(blocker);
    ok &= check(store.is_revision_current(0), "initial revision is zero");
    ok &= check(store.assign(RegionID{10}, ServerID{1}), "assign region 10");
    ok &= check(store.assign(RegionID{20}, ServerID{2}), "assign region 20");
    ok &= check(store.assign(RegionID{30}, ServerID{3}), "assign region 30");
    ok &= check(store.is_revision_current(3), "new leases increment revision");
    ok &= check(store.assign(RegionID{10}, ServerID{1}), "same-owner assignment is idempotent");
    ok &= check(!store.assign(RegionID{10}, ServerID{9}), "conflicting assignment rejected");
    ok &= check(store.is_revision_current(3), "idempotent/rejected assignment leaves revision unchanged");
    ok &= check(store.can_transfer(RegionID{20}, ServerID{2}, 1, ServerID{4}), "valid transfer advisory check");
    ok &= check(store.transfer(RegionID{20}, ServerID{2}, 1, ServerID{4}), "valid transfer commits");
    ok &= check(!store.can_transfer(RegionID{20}, ServerID{2}, 1, ServerID{5}),
                "stale transfer preflight rejected after ownership changes");
    ok &= check(!store.transfer(RegionID{20}, ServerID{2}, 1, ServerID{5}), "stale transfer rejected");
    auto moved = store.lease(RegionID{20});
    ok &= check(moved && moved->owner == ServerID{4} && moved->epoch == 2, "transfer persists owner and epoch");
    ok &= check(store.is_revision_current(4), "successful transfer increments revision once");
    bool first = false, second = false;
    std::thread a([&] { first = store.transfer(RegionID{10}, ServerID{1}, 1, ServerID{6}); });
    std::thread b([&] { second = store.transfer(RegionID{10}, ServerID{1}, 1, ServerID{7}); });
    a.join(); b.join();
    ok &= check(first != second, "exactly one concurrent CAS transfer wins");
    auto raced = store.lease(RegionID{10});
    ok &= check(raced && (raced->owner == ServerID{6} || raced->owner == ServerID{7}) && raced->epoch == 2,
                "concurrent transfer leaves one owner at epoch two");
    ok &= check(store.is_revision_current(5), "concurrent transfer increments revision exactly once");
    auto page1 = store.list_leases_after(RegionID{0}, 2);
    ok &= check(page1 && page1->leases.size() == 2 && page1->has_more &&
                page1->next_after == RegionID{20} && page1->revision == 5,
                "first keyset page is bounded and revision-consistent");
    auto page2 = store.list_leases_after(page1 ? page1->next_after : RegionID{0}, 2);
    ok &= check(page2 && page2->leases.size() == 1 && !page2->has_more &&
                page2->next_after == RegionID{30} && page2->revision == 5,
                "second keyset page reaches terminal cursor");

    bool same_owner_a = false, same_owner_b = false;
    std::thread same_a([&] { same_owner_a = store.assign(RegionID{40}, ServerID{8}); });
    std::thread same_b([&] { same_owner_b = store.assign(RegionID{40}, ServerID{8}); });
    same_a.join();
    same_b.join();
    ok &= check(same_owner_a && same_owner_b, "concurrent same-owner assignments are idempotent");
    auto same_owner_lease = store.lease(RegionID{40});
    ok &= check(same_owner_lease && same_owner_lease->owner == ServerID{8} &&
                same_owner_lease->epoch == 1 && store.is_revision_current(6),
                "same-owner assignment race creates one lease and one revision");

    bool competing_a = false, competing_b = false;
    std::thread competing_thread_a([&] { competing_a = store.assign(RegionID{50}, ServerID{9}); });
    std::thread competing_thread_b([&] { competing_b = store.assign(RegionID{50}, ServerID{10}); });
    competing_thread_a.join();
    competing_thread_b.join();
    ok &= check(competing_a != competing_b, "exactly one competing owner assignment wins");
    auto competing_lease = store.lease(RegionID{50});
    ok &= check(competing_lease &&
                (competing_lease->owner == ServerID{9} || competing_lease->owner == ServerID{10}) &&
                competing_lease->epoch == 1 && store.is_revision_current(7),
                "competing assignment race preserves one owner and one revision");

    // A mutation between keyset pages must invalidate a bootstrap snapshot.
    auto bootstrap_page1 = store.list_leases_after(RegionID{0}, 2);
    ok &= check(bootstrap_page1 && bootstrap_page1->revision == 7 &&
                bootstrap_page1->next_after == RegionID{20} && bootstrap_page1->has_more,
                "bootstrap first page captures the current registry revision");
    const ServerID replacement_owner = competing_lease && competing_lease->owner == ServerID{9}
        ? ServerID{10} : ServerID{9};
    ok &= check(store.transfer(RegionID{50}, competing_lease ? competing_lease->owner : ServerID{0},
                              1, replacement_owner),
                "concurrent bootstrap mutation transfers a later region");
    auto bootstrap_page2 = store.list_leases_after(
        bootstrap_page1 ? bootstrap_page1->next_after : RegionID{0}, 2);
    ok &= check(bootstrap_page2 && bootstrap_page2->revision == 8 &&
                bootstrap_page2->revision != (bootstrap_page1 ? bootstrap_page1->revision : 0),
                "page after concurrent mutation exposes a changed registry revision");
    ok &= check(!store.is_revision_current(bootstrap_page1 ? bootstrap_page1->revision : 0),
                "bootstrap revision fence rejects the mixed-revision page sequence");
    auto bootstrap_page3 = store.list_leases_after(
        bootstrap_page2 ? bootstrap_page2->next_after : RegionID{0}, 2);
    ok &= check(bootstrap_page3 && bootstrap_page3->revision == 8 &&
                bootstrap_page3->leases.size() == 1 &&
                bootstrap_page3->leases.front().region == RegionID{50} &&
                bootstrap_page3->leases.front().lease.owner == replacement_owner &&
                bootstrap_page3->leases.front().lease.epoch == 2,
                "subsequent page observes the transferred owner and incremented epoch");

    // A mutation after the terminal page must still invalidate the final bootstrap fence.
    ok &= check(store.transfer(RegionID{30}, ServerID{3}, 1, ServerID{12}),
                "mutation after terminal bootstrap page commits");
    ok &= check(!store.is_revision_current(bootstrap_page3 ? bootstrap_page3->revision : 0),
                "terminal-page revision fence detects a later authority mutation");
    ok &= check(store.is_revision_current(9),
                "post-bootstrap mutation advances registry revision exactly once");
    PostgreSqlRegionAuthorityStore reopened(connection);
    auto persisted = reopened.lease(RegionID{20});
    ok &= check(persisted && persisted->owner == ServerID{4} && persisted->epoch == 2,
                "lease survives adapter instance recreation");
    ok &= check(!store.list_leases_after(RegionID{0}, 0), "zero-sized page rejected");
    ok &= check(!store.list_leases_after(RegionID{0}, kMaxRegionAuthorityPageSize + 1), "oversized page rejected");

    // Exercise the final ownership epoch independently of registry revision.
    ok &= check(execute_sql(connection,
        "UPDATE dwe_region_authority_lease SET ownership_epoch = 18446744073709551614 WHERE region_id = 30"),
        "set lease epoch to one below uint64 maximum");
    ok &= check(store.transfer(RegionID{30}, ServerID{12}, UINT64_MAX - 1, ServerID{13}),
                "last available ownership epoch can be committed");
    auto max_epoch = store.lease(RegionID{30});
    ok &= check(max_epoch && max_epoch->owner == ServerID{13} && max_epoch->epoch == UINT64_MAX,
                "ownership transfer reaches uint64 maximum epoch");
    ok &= check(!store.can_transfer(RegionID{30}, ServerID{13}, UINT64_MAX, ServerID{14}),
                "transfer preflight rejects exhausted ownership epoch");
    ok &= check(!store.transfer(RegionID{30}, ServerID{13}, UINT64_MAX, ServerID{14}),
                "ownership transfer cannot wrap exhausted epoch");
    ok &= check(store.is_revision_current(10),
                "final ownership epoch transition increments registry revision once");

    // Independent adapter instances must coordinate transfer CAS through PostgreSQL.
    ok &= check(store.assign(RegionID{70}, ServerID{16}),
                "assign region for independent-store transfer race");
    PostgreSqlRegionAuthorityStore independent_a(connection);
    PostgreSqlRegionAuthorityStore independent_b(connection);
    bool independent_first = false, independent_second = false;
    std::thread independent_thread_a([&] {
        independent_first = independent_a.transfer(RegionID{70}, ServerID{16}, 1, ServerID{17});
    });
    std::thread independent_thread_b([&] {
        independent_second = independent_b.transfer(RegionID{70}, ServerID{16}, 1, ServerID{18});
    });
    independent_thread_a.join();
    independent_thread_b.join();
    ok &= check(independent_first != independent_second,
                "independent store instances allow exactly one transfer CAS winner");
    auto independent_lease = store.lease(RegionID{70});
    ok &= check(independent_lease &&
                (independent_lease->owner == ServerID{17} || independent_lease->owner == ServerID{18}) &&
                independent_lease->epoch == 2 && store.is_revision_current(12),
                "independent transfer race persists one owner and increments revision once");
    PostgreSqlRegionAuthorityStore restarted(connection);
    auto restarted_lease = restarted.lease(RegionID{70});
    ok &= check(restarted_lease &&
                (restarted_lease->owner == ServerID{17} || restarted_lease->owner == ServerID{18}) &&
                restarted_lease->epoch == 2,
                "lease owner and epoch survive adapter recreation after independent transfer");
    ok &= check(restarted.is_revision_current(12),
                "registry revision survives adapter recreation after independent transfer");

    // Rows and revision returned by a page must belong to one MVCC snapshot
    // while another connection repeatedly commits owner/epoch mutations.
    ok &= check(store.assign(RegionID{80}, ServerID{19}),
                "assign region for concurrent page snapshot consistency");
    const std::uint64_t snapshot_base_revision = 13;
    bool snapshot_mutations_ok = true;
    bool snapshot_reads_ok = true;
    PostgreSqlRegionAuthorityStore snapshot_reader(connection);
    std::thread snapshot_writer([&] {
        ServerID expected_owner{19};
        for (std::uint64_t epoch = 1; epoch <= 64; ++epoch) {
            const ServerID next_owner = expected_owner == ServerID{20} ? ServerID{21} : ServerID{20};
            if (!store.transfer(RegionID{80}, expected_owner, epoch, next_owner)) {
                snapshot_mutations_ok = false;
                return;
            }
            expected_owner = next_owner;
        }
    });
    for (int attempt = 0; attempt < 64; ++attempt) {
        auto snapshot = snapshot_reader.list_leases_after(RegionID{79}, 2);
        if (!snapshot) {
            snapshot_reads_ok = false;
            continue;
        }
        const auto row = std::find_if(snapshot->leases.begin(), snapshot->leases.end(),
            [](const RegionLeaseRecord& entry) { return entry.region == RegionID{80}; });
        if (row == snapshot->leases.end() || snapshot->revision < snapshot_base_revision ||
            snapshot->revision - snapshot_base_revision != row->lease.epoch - 1) {
            snapshot_reads_ok = false;
        }
    }
    snapshot_writer.join();
    ok &= check(snapshot_mutations_ok, "concurrent page snapshot mutations all commit");
    ok &= check(snapshot_reads_ok,
                "each page returns lease rows and registry revision from the same MVCC snapshot");
    auto snapshot_final = store.lease(RegionID{80});
    ok &= check(snapshot_final && snapshot_final->epoch == 65 && store.is_revision_current(77),
                "concurrent snapshot exercise preserves all 64 owner mutations and revisions");

    // Separate adapter objects must coordinate assignment races solely through PostgreSQL.
    PostgreSqlRegionAuthorityStore assignment_a(connection);
    PostgreSqlRegionAuthorityStore assignment_b(connection);
    bool independent_same_a = false, independent_same_b = false;
    std::thread independent_same_thread_a([&] {
        independent_same_a = assignment_a.assign(RegionID{90}, ServerID{22});
    });
    std::thread independent_same_thread_b([&] {
        independent_same_b = assignment_b.assign(RegionID{90}, ServerID{22});
    });
    independent_same_thread_a.join();
    independent_same_thread_b.join();
    auto independent_same_lease = store.lease(RegionID{90});
    ok &= check(independent_same_a && independent_same_b && independent_same_lease &&
                independent_same_lease->owner == ServerID{22} && independent_same_lease->epoch == 1 &&
                store.is_revision_current(78),
                "independent stores make concurrent same-owner assignment idempotent with one revision");

    bool independent_competing_a = false, independent_competing_b = false;
    std::thread independent_competing_thread_a([&] {
        independent_competing_a = assignment_a.assign(RegionID{100}, ServerID{23});
    });
    std::thread independent_competing_thread_b([&] {
        independent_competing_b = assignment_b.assign(RegionID{100}, ServerID{24});
    });
    independent_competing_thread_a.join();
    independent_competing_thread_b.join();
    auto independent_competing_lease = store.lease(RegionID{100});
    ok &= check(independent_competing_a != independent_competing_b && independent_competing_lease &&
                (independent_competing_lease->owner == ServerID{23} ||
                 independent_competing_lease->owner == ServerID{24}) &&
                independent_competing_lease->epoch == 1 && store.is_revision_current(79),
                "independent stores serialize competing assignments to one durable owner and revision");

    // Exercise the caller-side reconciliation path by discarding the transfer result.
    // This verifies authoritative read + stale-CAS safety, but does not inject a real
    // transport failure between PostgreSQL COMMIT and delivery of its acknowledgement.
    ok &= check(store.assign(RegionID{110}, ServerID{25}),
                "assign region for ambiguous transfer outcome reconciliation");
    (void)store.transfer(RegionID{110}, ServerID{25}, 1, ServerID{26});
    PostgreSqlRegionAuthorityStore outcome_resolver(connection);
    auto resolved_outcome = outcome_resolver.lease(RegionID{110});
    ok &= check(resolved_outcome && resolved_outcome->owner == ServerID{26} &&
                resolved_outcome->epoch == 2 && outcome_resolver.is_revision_current(81),
                "authoritative read resolves the committed owner, epoch, and registry revision");
    ok &= check(!outcome_resolver.transfer(RegionID{110}, ServerID{25}, 1, ServerID{27}),
                "replaying the original transfer CAS is rejected after the committed outcome");
    auto after_stale_replay = outcome_resolver.lease(RegionID{110});
    ok &= check(after_stale_replay && after_stale_replay->owner == ServerID{26} &&
                after_stale_replay->epoch == 2 && outcome_resolver.is_revision_current(81),
                "stale replay leaves the reconciled authority state and revision unchanged");

    // Drive the durable revision to its uint64 boundary and verify that a
    // failed state-changing transaction cannot leave a lease behind.
    ok &= check(execute_sql(connection,
        "UPDATE dwe_region_authority_revision SET revision = 18446744073709551614 WHERE singleton_id = 1"),
        "set revision to one below uint64 maximum");
    ok &= check(store.assign(RegionID{60}, ServerID{11}),
                "last available registry revision can be committed");
    ok &= check(store.is_revision_current(UINT64_MAX),
                "last successful mutation reaches uint64 maximum revision");
    ok &= check(store.assign(RegionID{60}, ServerID{11}),
                "same-owner idempotent assignment remains available at revision maximum");
    ok &= check(!store.assign(RegionID{60}, ServerID{12}),
                "conflicting assignment remains rejected at revision maximum");
    ok &= check(!store.transfer(RegionID{40}, ServerID{8}, 1, ServerID{12}),
                "valid-epoch transfer is rejected when registry revision is exhausted");
    auto unchanged = store.lease(RegionID{40});
    ok &= check(unchanged && unchanged->owner == ServerID{8} && unchanged->epoch == 1,
                "revision-exhausted transfer preserves the existing lease");
    ok &= check(!store.assign(RegionID{61}, ServerID{13}),
                "new assignment is rejected when registry revision is exhausted");
    ok &= check(!store.lease(RegionID{61}),
                "failed revision increment rolls back the inserted lease");
    ok &= check(store.is_revision_current(UINT64_MAX),
                "failed mutations leave exhausted revision unchanged");
    PostgreSqlRegionAuthorityStore recovered(connection);
    ok &= check(recovered.is_revision_current(UINT64_MAX),
                "exhausted registry revision survives adapter recreation");
    auto recovered_lease = recovered.lease(RegionID{60});
    ok &= check(recovered_lease && recovered_lease->owner == ServerID{11} &&
                recovered_lease->epoch == 1,
                "last committed lease survives adapter recreation at revision exhaustion");
    return ok ? 0 : 1;
}
