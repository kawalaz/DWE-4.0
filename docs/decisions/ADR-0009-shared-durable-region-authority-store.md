# ADR-0009: Shared durable region authority store

- **Status:** Proposed implementation contract; no production shared backend selected
- **Date:** 2026-12-27
- **Scope:** Region lease ownership, registry revisions, startup reconciliation

## Context

The current `IRegionAuthorityStore` contract is exercised by the process-local `RegionAuthority` implementation. It provides deterministic lease assignment, compare-and-swap transfer, authoritative reads, and revision-fenced keyset pagination. It is not durable or shared between server processes.

A multi-process world cannot use a process-local map as the source of truth. If two region servers independently accept ownership changes, or if a restart loses leases/revision state, routing can diverge and stale owners may continue serving. A production backend must preserve the same semantics across processes and restarts, not merely persist a periodically exported snapshot.

## Decision

A production implementation must be a shared transactional authority store. A relational database is the initial preferred implementation shape, but this ADR specifies observable semantics rather than committing to a vendor.

### Lease record

The durable logical record is:

- `region_id`: non-zero, unique primary key;
- `owner_server_id`: non-zero current owner;
- `ownership_epoch`: non-zero unsigned logical epoch, monotonically increasing for that region.

A lease is never inferred from a local route cache. Reconnect and request admission resolve the current owner/epoch from the authority store or use a separately defined, cryptographically authenticated lease cache with an explicit freshness protocol.

### Mutation transaction semantics

- **Assign:** insert a previously unassigned region at epoch 1. Repeating the exact same assignment is idempotent and does not advance the registry revision. A conflicting owner is rejected.
- **Transfer:** one atomic compare-and-swap requires the exact `(region_id, expected_owner, expected_epoch)`, checks that the next epoch and registry revision will not overflow, then writes the new owner and incremented epoch.
- **Revision:** every successful state-changing lease mutation increments one registry-wide monotonic revision exactly once in the same transaction. Rejected and idempotent operations do not increment it. Revision exhaustion rejects further mutations; wraparound is forbidden.
- **Acknowledgement:** success is returned only after the transaction's durable commit point. A false result from a remote store does not prove that no mutation committed: the database may commit while the connection fails before the acknowledgement reaches the caller. On an uncertain result, read the authoritative lease and reconcile owner, epoch, and registry revision before retrying. In particular, a stale transfer CAS must not be interpreted as proof that a prior transfer failed, and a different owner must never be attempted blindly.
- **Isolation:** concurrent writers must observe linearizable compare-and-swap behavior. A process-local mutex is not a substitute for shared transaction isolation.

### Pagination and startup snapshot semantics

- `list_leases_after` is ascending RegionID keyset pagination; OFFSET pagination is not acceptable for the production path.
- Each page returns its rows and the registry revision from the same consistent database snapshot.
- The cursor is exclusive, bounded page size is enforced, and the next cursor is the final returned region (or unchanged for an empty terminal page).
- The revision is global to the lease registry and increments on every successful lease mutation. Every page in a bootstrap pass must carry the same revision.
- `is_revision_current(expected)` is a point-in-time check against the committed registry revision. It does not reserve or freeze that revision.
- The bootstrap's final revision check is therefore not a serving lease. Every serving or mutation path must still compare the live owner and epoch, and durable world-state commits must atomically fence on the expected epoch.

A database implementation may use a singleton metadata row for the global revision. Lease mutation and revision increment must commit atomically. Page rows and revision must be read under one consistent snapshot; reading the revision in a separate transaction is invalid.

### Recovery and operations

- Startup must fail closed if the authority database is unavailable, corrupt, or cannot provide the required transaction/snapshot guarantees.
- A restored database backup must not silently roll epochs or the registry revision backwards while old servers may still be alive. Recovery procedures must fence old processes or restore a monotonic generation that invalidates all prior serving credentials.
- Operational telemetry should expose store availability, transaction conflicts, revision, rejected CAS operations, and reconciliation lag without treating local route state as authoritative.
- Schema migration must preserve region IDs, owners, epochs, and the global revision atomically. A partially migrated authority database must not admit region serving.

## Required conformance tests

- Two independent store instances racing the same transfer: exactly one expected-epoch CAS succeeds.
- Concurrent assignment of one region: one owner wins; same-owner retry is idempotent; conflicting owner is rejected.
- Every successful mutation advances the global revision exactly once; failed/idempotent operations do not.
- A page's rows and revision are from one snapshot while a concurrent mutation is attempted.
- Mutation between pages invalidates bootstrap; mutation after the terminal page invalidates the final revision fence.
- Restart preserves every lease, epoch, and revision.
- Revision and epoch exhaustion reject mutation without changing durable state.
- Commit-response loss is resolved by authoritative read/reconciliation, not unsafe blind replay.
- Database restore/migration cannot make an old owner/epoch valid again.

## Implementation boundary

The in-memory `RegionAuthority` remains the reference implementation for unit tests and single-process hosting. It is not production-ready for a multi-server deployment. No file-backed implementation should be introduced as a shortcut unless it can provide cross-process locking, crash-safe atomic persistence, linearizable CAS, and consistent page/revision snapshots. The next implementation step is a shared transactional adapter plus multi-instance integration tests against the selected database.
