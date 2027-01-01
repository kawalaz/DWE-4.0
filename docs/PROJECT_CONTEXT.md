### Fix bootstrap retry test authority readback (2026-12-30)
- The new mid-page authority-drift retry regression initially failed because its fixed-page test store implemented page reads but returned no lease from the point-lookup API. The bootstrap retry correctly completed, but the admission gate then performed a live authority check and the fixture falsely reported that the lease was absent.
- Updated the fixture to resolve point lookups from the same fixed page snapshot. This keeps the test's authority view internally consistent and validates that admission opens only after a stable full pass. No production behavior changed; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Fail closed for publisher-only rotation retry adapters (2026-12-30)
- Added a regression for a manifest publisher decorator that exposes publish but no readable backing manifest store. When the journal is fenced after an uncertain rotation, retry must return Indeterminate and retain the write fence rather than assuming the requested generation was committed.
- This complements coverage for readable publisher decorators and mismatched active generations. Exact-SHA CI is required; no local build/test was run. No PR/merge; master remains untouched.

### Reject rotation retry against a different active generation (2026-12-30)
- Added a regression to the committed-switch retry scenario: after generation 111 is active, force the journal recovery fence and retry as generation 112.
- The retry must return `Indeterminate` before recovery or writer rebinding, preserve the recovery fence, and reject a subsequent append. This verifies that a caller-provided active-segment path cannot override the generation authenticated by the active manifest.
- Exact-SHA CI is required; no local build/test was run. No PR/merge; `master` remains untouched.

### Preserve manifest-publisher decorators during uncertain rotation recovery (2026-12-29)
- Rotation retry now resolves the underlying durable manifest store from either the concrete store or a publisher decorator exposing its backing `store`. Publisher-only implementations without a readable manifest store fail closed and keep the journal fenced.
- Before active-segment recovery or writer rebinding, retry verifies that the active manifest candidate names exactly the requested generation. This prevents a retry for a different generation from binding the writer to a stale or unrelated active file.
- CI for the preceding commit exposed this template-instantiation error on Linux and Windows. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Fence journal appends after an indeterminate rotation (2026-12-29)
- Rotation now marks the in-memory journal as requiring explicit recovery when manifest publication is indeterminate or when the committed writer switch/re-anchor fails. `append()` checks this fence before refreshing from its currently bound store, preventing a stale old-segment adapter from clearing the fence and writing after the manifest may already reference a new generation.
- Added a regression where the manifest is durably committed but its acknowledgement is lost. The original journal must reject a subsequent append; fresh active-generation recovery must select the committed generation and retain only the pre-rotation record.
- Explicit recovery clears the fence. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Verify append waits across the journal generation commit (2026-12-29)
- Added a deterministic manifest-publication barrier to the rotation regression. A concurrent append is started while rotation is paused immediately before manifest publication completes; it must remain blocked behind the same process-local transaction gate.
- After releasing the manifest commit, rotation must switch and re-anchor the live writer before the waiting append proceeds. The test verifies the racing record exists only in the new mutable segment and survives fresh active-generation recovery alongside the checkpointed history.
- This tests the real append-versus-rotation ordering rather than only testing that rotation waits for an externally held mutex. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Verify generation recovery waits for local journal transactions (2026-12-29)
- Extended the active-generation recovery regression to run recovery on a worker thread while the main thread holds the same coordination lock's local transaction guard.
- The test verifies recovery cannot finish until the guard is released, then confirms it recovers the checkpoint plus mutable active suffix. This directly tests the recovery-side serialization added in the preceding commit.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Serialize generation recovery with journal writers (2026-12-29)
- Both immutable-generation recovery and mutable active-segment recovery now acquire the coordination lock's process-local transaction gate before checking lock ownership or reading candidate files.
- The gate remains held until the staged journal is fully validated and replaces the live journal, preventing a same-lock-object append or rotation thread from racing recovery. The OS file lock continues to provide cross-process exclusion.
- This serializes only operations that use the same coordination-lock object; independent lock objects in one process still rely on the OS lock semantics and must not be treated as sharing the process-local gate. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Serialize journal appends and rotation within one process (2026-12-29)
- Added a process-local recursive transaction gate to the coordination-lock object. Journal append acquires it before refreshing state and writing; rotation holds it from checkpoint capture through manifest commit, writer rebinding, and journal re-anchoring.
- OS-level file locking still provides cross-process exclusion. The new gate closes the separate same-process race where two threads share one lock object and both could observe its OS lock as already owned.
- The end-to-end rotation test now starts rotation on a worker thread while a local transaction guard is held, verifies rotation remains blocked, then releases the guard and verifies rotation completes. This tests serialization, not concurrent access to arbitrary journal objects that bypass the coordination-lock API.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Reject journal rotation while another process owns the lock (2026-12-29)
- Extended the end-to-end rotation regression with a second independently opened coordination-lock handle targeting the same lock file.
- While the original writer holds the lock, the competing handle must report Busy; attempting rotation through it must return LockNotHeld before checkpoint or manifest publication. The test verifies the journal state and manifest recovery view remain unchanged and the next active segment is not created.
- This validates cross-process transaction exclusion at the rotation entry point. It does not replace the caller's separate responsibility to quiesce concurrent threads sharing one journal object.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Verify generation-specific active-segment fallback (2026-12-28)
- Added a two-generation recovery regression: after publishing generation 53, its resolver intentionally returns no active file; recovery must continue to the previous manifest and load generation 52's retained mutable segment.
- The assertion verifies the previous generation is reported and its post-checkpoint transfer suffix remains present. This checks resolver-based fallback without treating a missing generation-specific active file as ambiguous I/O. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Reject cross-writer transfer identity reuse (2026-12-28)
- Extended the file-backed multi-writer regression: after writer A durably records transfer ID 9101, writer B must reject reuse of that ID for a different region while holding the shared journal lock, then successfully append a distinct transfer with the next contiguous sequence.
- This verifies stale in-memory transfer-identity state is refreshed from durable history before a second writer appends. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Reject pre-existing journals above a reopened store capacity (2026-12-28)
- Added a regression that writes two durable records under a two-record limit, then reopens the same journal through a store configured for one record. The restricted store must reject both reads and further appends while the original store confirms both existing records remain intact.
- This covers capacity tightening across process/object restarts and prevents a smaller configured bound from silently accepting an already-oversized journal. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Enforce file-journal capacity across store instances (2026-12-28)
- Extended the byte-capacity regression so the over-limit append is attempted through a second independently constructed FileRegionHandoffJournalStore targeting the same file while holding the coordination lock.
- This verifies the configured ceiling is derived from the durable file size under the file lock, rather than relying on per-object accounting; the original store must still read the single complete record afterward. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Fix bounded journal capacity regression fixture (2026-12-28)
- Corrected the file-journal store variable name in the new capacity-boundary test so all references use the declared instance. CI exposed this compile-time fixture error across Linux and Windows builds.
- No local build/test was run; exact-SHA CI is required to validate the correction. No PR/merge; `master` remains untouched.

### Enforce the configured file-journal capacity (2026-12-28)
- Added a cross-platform regression for the append-only file journal's configured byte ceiling. A record that exactly fills the capacity is durable; the next record is rejected as a definite non-write, and the original complete record remains readable.
- This verifies the bounded-storage contract without claiming journal rotation or checkpoint integration. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Distinguish missing and corrupt handoff generation manifests (2026-12-28)
- Generation recovery now reports `NoManifest` only when both manifest files are absent, and reports `InvalidManifest` when manifest files exist but none can be decoded. Genuine I/O ambiguity remains `Indeterminate`.
- Added regression coverage proving corrupt manifests are classified distinctly and failed recovery leaves the caller's existing journal state untouched. This improves operational diagnosis without weakening fail-closed recovery.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Verify recovery after PostgreSQL timeout failures (2026-12-28)
- Extended the PostgreSQL integration test to retry mutations after releasing a deliberately held revision-row lock. Both the lock_timeout and statement_timeout paths must recover on subsequent fresh adapter sessions and persist clean leases.
- This covers post-timeout adapter usability, not a real network disconnect around COMMIT. No local build/PostgreSQL test was run; exact-SHA CI is required.
### Verify PostgreSQL statement timeout independently (2026-12-28)
- Added an integration regression that holds the shared revision row lock, disables lock_timeout, and verifies statement_timeout independently bounds the blocked mutation and fails closed.
- The existing lock-timeout scenario remains separate, so both session-level PostgreSQL bounds are exercised independently. No local build/PostgreSQL test was run; exact-SHA CI is required.

### Clarify ambiguous PostgreSQL COMMIT outcomes (2026-12-28)
- Documented the remote-store contract: a failed/false mutation result can be ambiguous if the database commits but the acknowledgement is lost. Callers must resolve owner, epoch, and registry revision through authoritative reads before retrying a transfer; they must not blindly select another owner.
- Clarified the existing integration scenario's scope: it discards the mutation result and verifies authoritative reconciliation plus stale-CAS safety, but does not simulate a real transport break between server-side COMMIT and acknowledgement delivery. Fault-injection through a PostgreSQL-aware proxy remains future test infrastructure, not a claim of current coverage.
- No production behavior changed and no local build/PostgreSQL test was run. Exact-SHA CI is required. No PR/merge; `master` remains untouched.
### Reject truncated PostgreSQL connection strings (2026-12-28)
- The libpq adapter now rejects connection strings containing embedded NUL bytes before passing them to its C-string parser. Without this guard, the suffix would be silently ignored and the adapter could connect to a different endpoint than the caller supplied.
- Added an integration regression that constructs a connection string with an embedded NUL and verifies the adapter fails closed. No local build/PostgreSQL test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Bound PostgreSQL connection establishment time (2026-12-28)
- The libpq adapter now parses both keyword-style connection strings and PostgreSQL URIs, preserves supplied options, and applies a five-second connect_timeout when the caller has not configured one. Explicit caller timeout values remain authoritative.
- Added a PostgreSQL integration regression that verifies an unreachable loopback endpoint fails closed instead of being treated as an available authority store. This bounds connection establishment only; query/statement deadlines, pooling, retry policy, and operational metrics remain separate work.
- No local PostgreSQL service/build was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Correct integration-test include separation (2026-12-27)
- Corrected the algorithm/stdlib include boundary in the concurrent PostgreSQL page-snapshot integration fixture. This is a source-formatting correction discovered during post-commit inspection; the preceding CI run for the parent SHA was green, but this exact follow-up SHA must be validated independently.
- No local build/test was run. No PR/merge; `master` remains untouched.

### Verify PostgreSQL page rows and revision share one MVCC snapshot (2026-12-27)
- Extended the PostgreSQL 17 integration test with concurrent repeated transfers of one region while another adapter repeatedly reads keyset pages.
- Every returned page must pair the lease epoch with the matching global registry revision; the test checks the invariant across concurrent commits, then verifies all mutations committed.
- This directly exercises ADR-0009's requirement that page rows and revision come from one repeatable-read snapshot. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Verify PostgreSQL bootstrap fence after the terminal page (2026-12-27)
- Extended the PostgreSQL integration scenario to mutate a region after the terminal bootstrap page has been read. The previously captured page revision must fail is_revision_current, and the committed mutation must advance the global revision exactly once.
- This covers the post-terminal-page gap in ADR-0009 against the real PostgreSQL adapter, complementing the existing between-pages mutation test. Updated later expected revision values accordingly. No local PostgreSQL test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Correct PostgreSQL integration revision expectations after bootstrap race (2026-12-27)
- The first CI run for the bootstrap-page mutation test exposed stale expected revision values in later assertions: the added successful transfer correctly advanced the registry revision by one, but the subsequent epoch-exhaustion and independent-store tests still expected the pre-change values.
- Updated those assertions from 8 to 9 and from 10 to 11. No production adapter behavior changed; the failure was in integration-test bookkeeping. The previous exact-SHA CI run failed only in `postgresql-libpq (linux)`; all other required jobs passed. Re-run exact-SHA CI after this correction. No local PostgreSQL test was run; no PR/merge; master remains untouched.

### Reject PostgreSQL bootstrap pages spanning a concurrent authority mutation (2026-12-27)
- Added a multi-page integration scenario that captures the registry revision on page one, transfers a region beyond that page, and reads subsequent pages.
- The test verifies the later page carries a newer revision, the original revision fence is no longer current, and the final page exposes the new owner/epoch. This proves callers can detect and reject a bootstrap assembled across different authority snapshots. No local PostgreSQL test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Verify PostgreSQL lease and revision durability across adapter recreation (2026-12-27)
- Extended the PostgreSQL integration test to construct fresh adapter instances after committed mutations and verify both the lease owner/epoch and global registry revision remain intact.
- Repeated the restart check at registry revision exhaustion, including the last successfully committed lease, while prior rejected mutations must leave durable state unchanged. This covers adapter recreation against the same database; it is not a database-process crash or backup/restore test. No local PostgreSQL test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Verify PostgreSQL transfer CAS across independent store instances (2026-12-27)
- Added a PostgreSQL integration race using two separately constructed adapter instances and concurrent transfers with the same expected owner/epoch. Exactly one CAS must win, the durable lease must advance to epoch 2, and the registry revision must advance exactly once.
- This directly covers ADR-0009's multi-instance conformance requirement rather than relying only on two threads sharing one adapter object. Exact-SHA CI is required; no local PostgreSQL test was run. No PR/merge; master remains untouched.

### Exercise transfer rejection at registry revision exhaustion (2026-12-27)
- Corrected the PostgreSQL integration fixture so the transfer attempted at registry revision UINT64_MAX uses a separate lease with a valid, non-exhausted ownership epoch. The previous assertion used a stale owner/epoch and therefore could pass without exercising the revision-exhaustion guard.
- The regression now verifies the valid-epoch transfer is rejected specifically because the global revision cannot advance, and that the lease remains unchanged. Also removed a duplicated comment in the test fixture. Exact-SHA PostgreSQL CI is required; no local database test was run. No PR/merge; master remains untouched.

### PostgreSQL ownership-epoch exhaustion coverage (2026-12-27)
- Extended the PostgreSQL integration test to move a lease to the final available ownership epoch and verify that the transfer commits exactly once with the matching registry revision increment.
- Both the advisory preflight and decisive transfer reject another move at UINT64_MAX; the persisted owner and epoch remain unchanged. This complements registry-revision exhaustion and rollback coverage. No local PostgreSQL service was available; exact-SHA CI is required. No PR/merge; master remains untouched.

### PostgreSQL authority revision-exhaustion and rollback coverage (2026-12-27)
- Extended the PostgreSQL 17 integration test to drive the registry revision to UINT64_MAX, verify the final available mutation commits, and confirm idempotent assignment remains valid without consuming a revision.
- Conflicting assignment and transfer are rejected after exhaustion. A further absent-region assignment exercises the transaction boundary where the lease insert succeeds but the revision increment cannot; the test verifies rollback leaves no lease behind and the revision remains unchanged.
- The integration fixture uses a direct SQL update only to place the durable revision at the boundary; all operations under test still go through the production adapter. No local PostgreSQL service was available; exact-SHA CI is required. No PR/merge; master remains untouched.

### Validate recovery records before classifying authority state (2026-12-27)
- The read-only handoff recovery assessor now validates the complete journal-record shape before interpreting its event. Records without a durable sequence, transfer identity, valid event payload, or required snapshot/delta milestones are rejected as StateMismatch instead of being treated as terminal or actionable recovery states.
- Added a regression for an Activated-shaped record with no durable journal sequence. ReconciliationRequired still receives host-inspection classification only when its journal record itself is valid.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Require a stable target route for terminal handoff recovery (2026-12-27)
- Recovery assessment now classifies an Activated journal record as terminal only when the target-owned route is Active or Unavailable and has no pending migration_target. A leftover migration marker or a still-migrating route is a state mismatch, not a completed handoff.
- Added regressions for both inconsistent target-route shapes. Exact-SHA CI is required; no local build/test was run. No PR/merge; master remains untouched.

### Reconciliation-marker write failure coverage (2026-12-26)
- Added regression coverage for the second failure boundary: after snapshot storage reports an indeterminate outcome, the journal may also reject the `ReconciliationRequired` marker as definitely not written. The coordinator remains quarantined, never calls target staging, and refuses retries; recovery exposes only the last confirmed `Begun` milestone for a host decision.
- No production behavior changed in this test-only follow-up. Exact-SHA CI is required; no local build/test was run.

### Journal indeterminate snapshot-store outcomes (2026-12-26)
- When durable snapshot persistence reports an indeterminate outcome, the handoff coordinator now attempts to append ReconciliationRequired before quarantining the transfer. The store may have published the snapshot even though it could not confirm durability; leaving only Begun would hide that uncertainty from the journal's direct recovery view.
- Added a coordinator regression proving that the host staging callback is not invoked and the reconciliation marker records the snapshot sequence after an indeterminate store result.
- Exact-SHA CI is required; no local build/test was run. No PR/merge; master remains untouched.

### Block retries after ambiguous snapshot staging (2026-12-26)
- Follow-up CI exposed that the exception path set `journal_failed_`, but `stage_snapshot` did not consult it on entry. A second call could therefore invoke the staging callback again despite the quarantine.
- The entry guard now rejects all further staging attempts once the journal/coordinator is marked failed. Regression coverage verifies the callback is called only once.
- Exact-SHA CI is required; no local build/test was run.

### Quarantine ambiguous snapshot staging during region handoff (2026-12-26)
- `RegionHandoffCoordinator::stage_snapshot` now catches exceptions from the host staging callback. Because the callback may have partially mutated isolated target state, journal mode persists `ReconciliationRequired` and the coordinator blocks automatic retries.
- A callback returning `false` remains a definite no-op contract and is retryable. Added a regression proving that a throwing callback is invoked once and the reconciliation marker survives journal recovery.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Quarantine ambiguous client-scope notification during region handoff (2026-12-26)
- `RegionHandoffCoordinator::commit_authority` now treats an exception from the post-fence client replication-scope notification callback as ambiguous. The authority lease remains committed, the journal records `ReconciliationRequired`, and the coordinator blocks automatic retries.
- A callback returning `false` is explicitly required to make no client-scope mutation; only that definite no-op failure remains retryable. Added a regression proving that a throwing callback is invoked once and the reconciliation marker survives journal recovery.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Close region handoff delta stream after sealing (2026-12-26)
- `RegionHandoffCoordinator::apply_final_delta` now accepts deltas only while the source is frozen and before `FinalDeltaSealed`. Previously, a delta could be applied to target staging after the durable final-sequence marker, leaving staged state ahead of the committed handoff record.
- A throwing delta callback is treated as ambiguous: journal mode records `ReconciliationRequired`, and the coordinator is poisoned so the same delta cannot be retried automatically. A callback returning `false` must guarantee that it made no staging mutation.
- Added regressions for rejecting post-seal deltas and for a throwing callback that persists the reconciliation marker and blocks retries. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Reject late heartbeat responses at receive time (2026-12-26)
- A matching pong received at or after its outstanding ping deadline is now classified as a heartbeat timeout immediately in `on_frame`, rather than being accepted until the next periodic `poll`.
- The control-plane service closes the expired session with `HeartbeatTimeout` diagnostics and increments its timeout metrics; it no longer misclassifies this race as a protocol violation.
- Added deterministic coverage for a matching pong arriving exactly at the deadline without an intervening monitor poll. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Cover out-of-order inbound heartbeat sequences (2026-12-26)
- Added a regression for a peer sending sequence 5 followed by sequence 4. The monitor must reject the older frame, not only an exact replay.
- The implementation already enforces strict monotonicity with `sequence <= last_remote_sequence`; this change locks that behavior into the unit tests.
- No local build/test was run. Exact-SHA CI is required; no PR/merge; `master` remains untouched.

### Reject re-registration of timed-out heartbeat sessions (2026-12-26)
- `ControlPlaneHeartbeatMonitor::authenticated` no longer reports success when the same session/server pair is re-registered after its heartbeat timeout has been latched. The timed-out peer remains terminal until the caller disconnects it; a fresh authenticated session must be registered after removal.
- Added a regression proving that same-identity re-registration is still idempotent while healthy, but fails after timeout. This keeps the return value consistent with the monitor's terminal timeout state.
- No local build/test was run. Exact-SHA CI is required; no PR/merge; `master` remains untouched.

### Enforce the documented POSIX secret-file modes (2026-12-26)
- POSIX secret-file loading now accepts only permission modes 0600 and 0400, matching the public API contract. Previously it rejected group/other access but still accepted owner-executable modes such as 0700.
- Added a POSIX regression proving mode 0700 is refused while the existing 0400 acceptance test remains. Windows behavior is unchanged.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Test secret-file parser size boundaries (2026-12-26)
- Added cross-platform file-loader regressions for both sides of the parser's 4096-byte decoded-secret limit: exactly 4096 bytes is accepted, while 4097 bytes is refused.
- This is test-only coverage of the existing parser bound; no runtime behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Document secret-file path safety contract in public API (2026-12-26)
- Expanded `SecretFile.h` documentation to state that parent components must be real directories (no POSIX symlinks or Windows reparse points), POSIX group/other permission restrictions, and the Windows ACL/path-based TOCTOU limitations.
- Documentation-only; runtime behavior is unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Reject secret-file paths with non-directory parent components (2026-12-26)
- Added a cross-platform regression that places a valid secret file at an intermediate path component, then attempts to load a child beneath it. The loader must fail closed rather than treating a regular file as a directory.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Hold Windows secret parent handles through final file open (2026-12-25)
- Reworked Windows secret-file opening so each validated parent directory handle remains open until the final file handle is acquired. Ancestor handles omit `FILE_SHARE_DELETE`, preventing a concurrent rename/replacement of an already-validated directory during the path-based final open.
- The final file is still opened with `FILE_FLAG_OPEN_REPARSE_POINT` and validated from its own handle. This narrows the parent-path TOCTOU window but is not a fully handle-relative traversal; Windows native handle-relative opening remains a possible future hardening step.
- Existing parent reparse-point regressions cover rejection behavior. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Test POSIX no-follow directory traversal across symlink and parent components (2026-12-25)
- Added direct regression coverage for `open_directory_without_symlinks`: a path that encounters an ancestor directory symlink before a subsequent `..` component must fail to open.
- The existing store-constructor regression exercises the higher-level validator; this new assertion independently covers the descriptor-relative `openat(O_NOFOLLOW)` walker itself.
- Test-only change. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Preserve parent traversal components in POSIX directory-handle traversal (2026-12-25)
- Updated the POSIX no-follow directory walker to build relative paths from the current directory without calling `std::filesystem::absolute`, preserving caller-supplied components such as a symlink followed by `..` until each component is opened with `openat(O_NOFOLLOW)`.
- This aligns handle-relative traversal with the constructor-time path validator and prevents path conversion from hiding a component before the no-follow walk. It remains defense-in-depth and does not claim to eliminate all concurrent filesystem races.
- No local build/test was run. Exact-SHA CI is required; no PR/merge; `master` remains untouched.

### Pin checkpoint generation operations to directory handles (2026-12-24)
- On POSIX, the checkpoint store now opens and pins its configured directory without following symlinks. Temporary creation, immutable publication (linkat), cleanup (unlinkat), reads (openat), and directory fsync are all relative to that descriptor.
- POSIX checkpoint reads now validate file type and size from the opened descriptor rather than performing path-based metadata checks before opening.
- Added a regression that renames and replaces the configured directory after store construction, then verifies checkpoint publication and loading remain attached to the original directory.
- Windows checkpoint operations still use path-based APIs and require equivalent handle-relative hardening. Other file stores also remain to be migrated.
- No local build/test was run. Exact-SHA CI is required; no PR/merge; master remains untouched.

### Pin append-only journal parent directory against path replacement (2026-12-24)
- On POSIX, the append-only journal now securely opens and pins its parent directory without following symlinks, then uses `openat` for journal reads and appends and the pinned descriptor for directory durability flushes.
- Added a regression that renames the parent after store construction and verifies operations remain in the original directory rather than following the replacement path.
- This is incremental POSIX hardening for the append-only journal only. Other stores and the Windows implementation still need equivalent handle-relative operations; path-based checks are not a complete TOCTOU defense.
- No local build/test was run. Exact-SHA CI is required; no PR/merge; `master` remains untouched.

### Preserve symlink checks across parent traversal components (2026-12-24)
- Fixed `FileStorePathSafety` to inspect path components before applying `..` traversal; lexical normalization previously could erase a symlink component before validation.
- Added a POSIX regression that supplies a path containing an ancestor symlink followed by `..` and requires the snapshot store constructor to reject it.
- This closes a path-normalization bypass in the path-based checks; it does not eliminate concurrent rename/replacement TOCTOU races.
- No local build/test was run. Exact-SHA CI is required; no PR/merge; `master` remains untouched.

### Reject symlinked ancestors for all handoff file stores (2026-12-24)
- Integrated the shared `FileStorePathSafety` path validation helper into the checkpoint, log-segment, manifest, append-only journal, and coordination-lock constructors; snapshot storage already used it.
- Store-directory constructors validate the full configured directory path before and after directory creation. Journal and lock constructors validate the resolved parent directory, including the current directory when the supplied path has no parent component.
- Expanded the POSIX ancestor-symlink regression to cover all six file-backed components, not only snapshot storage.
- This is path-based defense-in-depth and does not close hostile concurrent rename/replacement (TOCTOU) races; handle-relative traversal remains a separate hardening task.
- No local build/test was run. Exact-SHA CI is required; no PR/merge; `master` remains untouched.

### Reject symbolic links in durable region snapshot reads (2026-12-24)
- Replaced stream-based snapshot reads with handle-based reads that refuse reparse points on Windows and use `O_NOFOLLOW` plus `fstat(S_ISREG)` on POSIX.
- The reader now bounds the opened regular file's size and reads exactly the size reported by the validated handle, avoiding symlink traversal and special-file blocking.
- Added a POSIX regression proving a symlink to a valid snapshot cannot be read or treated as a durable idempotent write; startup inventory classifies it as non-regular.
- No local build/test was run. Exact-SHA CI is required; no PR/merge; `master` remains untouched.

### Verify independent expiry of interleaved replication batches (2026-12-24)
- Added a deterministic staggered-time regression: the older partial sequence expires at its deadline while a newer interleaved sequence remains buffered, completes, and releases its byte accounting.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Verify interleaved replication batch assembly (2026-12-24)
- Added a unit regression that interleaves fragments from two distinct logical replication sequences and verifies independent completion and exact pending-byte cleanup.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Verify exact replication ACK timeout boundary (2026-12-24)
- Made the transport integration test drive the ACK deadline from a fixed steady-clock time point.
- It verifies no recovery at 499 ms and automatic snapshot recovery exactly at the configured 500 ms deadline, then verifies a repeated poll at the same time does not immediately time out the replacement snapshot.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Verify replication fragment timeout boundary (2026-12-24)
- Made the assembler timeout regression deterministic with a fixed monotonic clock point.
- It now proves the incomplete batch and byte accounting remain intact at 9 ms, then are fully released exactly at the configured 10 ms deadline.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Reject invalid replication fragment-assembly timeouts (2026-12-24)
- `ReplicationChunkAssembler` now rejects zero and negative timeout durations at construction, matching the positive-timeout contract already enforced by the replication ACK coordinator.
- Added unit regressions for both invalid values; normal positive timeout and deterministic expiration behavior remain unchanged.
- Corrected test setup ordering so the assertion helper is declared before the new checks.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Verify partial replication batch retry reuses accepted chunks (2026-12-24)
- Added a chunk-assembler regression that accepts the first chunk, simulates a transport retry from chunk zero, and verifies the identical duplicate is ignored while the remaining chunks complete the original logical batch.
- The test also verifies successful completion releases all pending batch and byte accounting. This directly covers the receiver side of `ReplicationSessionCoordinator` retaining and retransmitting the same batch after partial transport admission. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Reject suffix events after terminal transfer state (2026-12-23)
- Added a checkpoint-suffix recovery regression for a transfer already marked `Activated`.
- A subsequent `ActivationIntent` record attempts to resurrect the terminal transfer; recovery must reject it and expose no partial state.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Reject snapshot-sequence mutation during checkpoint suffix recovery (2026-12-23)
- Added a recovery regression with a checkpointed `SourceFrozen` transfer carrying snapshot sequence 40.
- The suffix uses the legal next event `FinalDeltaSealed` but attempts to change the snapshot sequence to 41 while sealing final delta 44; recovery must reject the mutation and expose no partial transfer state.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Recover checkpoint state through an empty log suffix (2026-12-23)
- Extended the full generation-publisher/recovery integration test with a checkpoint that already contains one valid transfer record and an empty DWHL suffix.
- The generation must publish and recover as active, preserving the checkpointed transfer count and advancing next_sequence from the checkpoint base without requiring suffix records.
- This distinguishes a valid empty suffix from an empty journal and verifies checkpoint state survives the complete durable generation path. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Persist and recover empty log-segment generations (2026-12-23)
- Extended the immutable DWHL generation-store test beyond codec round-trip: publish an empty segment, verify identical republish returns `AlreadyExists`, and load it using its generation, base sequence, and digest.
- The loaded output must preserve generation/base metadata and contain no records. This covers the durable store path when a checkpoint already includes the full journal.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Accept final non-exhausted log-segment sequence (2026-12-23)
- Added a positive DWHL codec boundary test for a one-record suffix whose final sequence is `UINT64_MAX - 1`.
- The segment must encode and decode successfully with its generation, base sequence, and final record sequence preserved. This complements the rejection case for a record at `UINT64_MAX` and verifies the precise exhaustion boundary.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Verify indeterminate publication short-circuits later stages (2026-12-22)
- Extended generation-publisher fault injection to count calls at each storage boundary. An indeterminate checkpoint must prevent segment and manifest publication; an indeterminate segment must prevent manifest publication; an indeterminate manifest is propagated after both immutable inputs have been prepared.
- This verifies that ambiguous outcomes stop the transaction immediately instead of allowing later writes to obscure which generation may have become durable. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Preserve indeterminate generation-publication outcomes (2026-12-22)
- `FileRegionHandoffJournalGenerationPublisher` now propagates the explicit `Indeterminate` result from checkpoint, log-segment, and manifest stores instead of flattening it into a generic stage failure. Callers can distinguish a possibly durable operation from a known pre-commit failure and must stop for recovery before retrying.
- Added fault-injection coverage for all three publication boundaries. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Fix epoch-overflow regression fixture compilation (2026-12-22)
- CI #1400 exposed that the new epoch-overflow regression referenced `limits` before its declaration. The test now creates a local `RegionStateTransferLimits` fixture before constructing its receiver; production behavior is unchanged.
- CI #1400 exact SHA `e93dbde1e8c67fe83e72a8063316fd9c3892e751` failed at compile time in Linux GCC, Clang, GCC ASan, Windows MSVC and both mTLS adapter builds because the shared coordinator test target did not compile. `gns-adapter` remained skipped. No local build/test was run.

### Reject handoff at the maximum authority epoch (2026-12-22)
- `RegionHandoffCoordinator::begin` now rejects `source_epoch == UINT64_MAX` before writing `Begun` or invoking migration preflight. The migration coordinator cannot advance that epoch, so persisting a transfer that can never commit only creates unnecessary abort/reconciliation state.
- Added a regression proving the maximum epoch is rejected with zero journal appends and the coordinator remains idle. This is input validation only; authority, route and journal recovery semantics are unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Reject reparse points for the append-only handoff journal (2026-12-22)
- Hardened FileRegionHandoffJournalStore append and read paths: POSIX opens use O_NOFOLLOW|O_NONBLOCK and validate the opened descriptor with fstat/S_ISREG; Windows opens the reparse point itself and validates disk, non-reparse, non-directory handle metadata.
- Added a cross-platform symlink regression proving append and read_all reject the linked journal path rather than touching its target. Existing FIFO tests for immutable generation stores remain unchanged.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Reject Windows reparse points in handoff generation reads (2026-12-22)
- Added Windows-only filesystem regressions that create file symbolic links for checkpoint, DWHL segment, and active manifest paths, each targeting an ordinary file. All three load APIs must return IoError rather than follow the reparse point.
- The tests use the unprivileged symbolic-link creation flag supported by current Windows CI runners. POSIX FIFO rejection coverage remains unchanged.
- Test/documentation-only; production handle validation is unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Reject validly encoded handoff segments with a manifest digest mismatch (2026-12-22)
- Extended generation-recovery tests with an active DWHL segment that remains structurally valid but has changed record content, while the active manifest retains the original segment digest.
- Recovery must reject the active candidate on digest mismatch and restore the previous complete generation. This exercises integrity validation separately from truncated/undecodable segment handling.
- Test/documentation-only; production recovery already checks the digest before decoding. No local build/test was run; exact-SHA CI is required.

### Fall back from a corrupt active handoff log segment (2026-12-22)
- Extended filesystem generation-recovery coverage by restoring the active checkpoint and then replacing only its referenced active DWHL segment with truncated/corrupt bytes.
- Recovery must reject the active generation and replay the previous complete checkpoint plus suffix, matching the existing missing-segment and corrupt-checkpoint fallback guarantees.
- Test/documentation-only hardening; production recovery behavior is unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Verify caller-owned handoff journal lock lifetime (2026-12-22)
- Extended coordinator coverage for both lock ownership paths: the coordinator releases a lock it acquires itself, but preserves a lock already acquired by the host. This protects host transactions that span multiple durable journal/checkpoint/segment/manifest operations.
- The test store verifies that the same owned lock reaches the journal append boundary in both cases. No production host integration or full generation-rotation transaction is introduced here. No local build/test was run; exact-SHA CI is required.

### Acquire the journal-wide lock for coordinator appends (2026-12-22)
- Wired the shared FileRegionHandoffJournalCoordinationLock into the durable RegionHandoffCoordinator constructors. Each journal append acquires the lock when it is not already owned, passes the same lock into the store, and releases it only when the coordinator acquired it; a caller-held lock remains held for a larger append/checkpoint/segment/manifest transaction.
- Added a coordinator regression proving the store observes the held lock and that the coordinator releases its own short-lived acquisition. Existing in-memory journal adapters remain usable without a lock.
- This does not yet introduce a production host that constructs the durable coordinator or own the complete checkpoint/segment/manifest rotation workflow. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Fix repeated mTLS reconnect client completion accounting (2026-12-22)
- The Windows separate-process repeated reconnect test now records the exact session that received a PONG and only completes after the latest authenticated peer-10 session receives its own PONG. This prevents a PONG from the previous replacement from satisfying the final-session condition and causing premature client shutdown before the server observes the final reconnect.
- Root cause was test-side completion accounting; production mTLS transport was not changed. CI must validate Windows and Linux exact-SHA behavior. No local build/test was run.

### Require journal-wide lock for immutable checkpoint and segment publication (2026-12-22)
- Checkpoint and DWHL segment generation stores now require a held `FileRegionHandoffJournalCoordinationLock` for every publication attempt and return an explicit `LockNotHeld` result otherwise. This brings their API boundary in line with manifest publication and the ADR-0008 writer/recovery serialization rule.
- Unit coverage verifies lock rejection, successful publication while holding the lock, immutable idempotency/conflict behavior, and generation recovery setup under the same lock.
- Loading remains read-only and does not require the writer lock; callers still own the transaction spanning capture, generation writes, and manifest commit. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Add versioned region handoff log segment image codec (2026-12-22)
- Added DWHL v1 segment image format: generation, base sequence, header checksum, and contiguous encoded journal records. Empty suffix segments are valid; sequence overflow, gaps, malformed records, and header corruption are rejected.
- Exposes a digest over the complete encoded segment image for the manifest's `log_segment_digest` field. FNV-1a is accidental-corruption detection only, not authentication.
- This is a codec only. No durable segment file store, append locking, manifest-to-file recovery validation, rotation, or GC. No local build/test was run; exact-SHA CI is required.

### Publish active and previous region handoff journal manifests (2026-12-22)
- Added FileRegionHandoffJournalManifestStore to publish fixed-size DWHM manifests through a verified temporary file, preserve the previous active manifest, and atomically replace the active pathname.
- Candidate loading returns valid active then previous manifests; a corrupt active file does not prevent fallback to a valid previous manifest. Older generations are rejected and identical active publication is idempotent.
- This remains a storage primitive: it does not validate referenced checkpoint/log digests or generations, add log segment headers/rotation, coordinate with journal append locks, migrate v1 journals, or garbage-collect files. Callers must externally serialize publication and appends. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Recover region handoff journal from checkpoint plus suffix (2026-12-22)
- Added RegionHandoffJournal::recover_from_checkpoint(): it validates the checkpoint base, seeds latest-record and transfer-ID identity indexes, then replays only the contiguous post-checkpoint suffix through the existing transition and immutable-milestone checks.
- Checkpoint and suffix are staged in temporary maps; any invalid checkpoint, unreadable suffix, corrupt record, sequence gap, transfer-ID identity conflict, or invalid transition leaves the journal empty and recovery-required. Terminal transfer records remain identity tombstones.
- Added tests for checkpoint-only recovery, a valid suffix transition, sequence-gap rejection, transfer-ID reuse rejection after checkpoint, and invalid checkpoint rejection.
- This remains a caller-supplied checkpoint/suffix API. The filesystem store still persists the v1 append-only log only; no checkpoint file persistence, manifest, atomic generation rotation, migration, truncation, or cleanup is implemented. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Implement versioned region handoff journal checkpoint codec (2026-12-22)
- Added a standalone checkpoint data structure and v1 binary codec. The format carries a nonzero generation, last global sequence, transfer count, canonical latest-record entries, and a checksum over the complete header and record payload.
- Encoding sorts entries by transfer ID; decoding requires canonical strictly increasing IDs, valid record checksums/fields, unique latest-record sequences, exact payload/count agreement, no trailing bytes, and a latest-record sequence equal to the checkpoint base sequence. Empty checkpoints are valid only at sequence zero. Terminal records remain present as transfer-ID tombstones.
- Added unit coverage for empty and terminal checkpoints, canonical ordering, checksum/version/count/trailing-byte corruption, duplicate identities/sequences, zero generation, and impossible sequence state.
- This is codec-only: the live journal still recovers from v1 full history. No checkpoint persistence, log generations, manifest publication, migration, truncation, or automatic cleanup is implemented. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Cover journal store read failure after a prior successful recovery (2026-12-21)
- Extended the in-memory journal-store test double to simulate read failure and added a regression that first recovers valid records, then makes the store unreadable and retries recovery. The test verifies the journal reports StoreReadFailed, exposes no stale records, resets its next sequence, and remains recovery-required.
- Complements the corrupt-record retry test from the preceding change. Recovery stays read-only and fail-closed; no replay, repair, authority mutation, or route changes. No local build/test was run; exact-SHA CI is required.

### Clear stale journal state before recovery attempts (2026-12-21)
- RegionHandoffJournal::recover() now clears the previously recovered in-memory index and resets the next sequence before reading durable records. If a later recovery attempt fails, callers cannot observe records left over from an earlier successful recovery as if they described the current store.
- Added a regression that recovers a valid journal, corrupts the backing store, retries recovery, and verifies the failed attempt leaves no trusted records and keeps recovery-required set.
- Recovery remains fail-closed and read-only; no journal repair, replay, authority mutation, or route changes. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Expose per-transfer snapshot reconciliation findings (2026-12-21)
- Each RegionHandoffStartupTransferAssessment now carries the exact snapshot reconciliation findings associated with its transfer ID, in addition to the consistency flag.
- Added assertions that manifest mismatch and unreadable snapshot findings retain their issue type and transfer ID in the per-transfer startup view.
- Store-wide findings remain aggregate-level; this does not copy them onto every transfer. Assessment remains read-only. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Verify per-transfer snapshot evidence in startup assessment (2026-12-21)
- Added startup-assessment regressions proving a journal/snapshot manifest mismatch and an unreadable snapshot are attributed to the matching transfer, setting its snapshot_evidence_consistent flag to false and requiring host inspection.
- This complements the existing clean-evidence and store-wide failure coverage: snapshot findings remain transfer-scoped where an ID is known, while unreadable inventory remains an aggregate-wide condition.
- Assessment remains read-only; no snapshot repair, adoption, deletion, replay, or authority/routing mutation is introduced. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Add per-transfer startup inspection decision (2026-12-21)
- Added `RegionHandoffStartupTransferAssessment::requires_host_inspection()`, combining that transfer's snapshot evidence, journal-bound lease/route consistency, and terminal/non-terminal recovery disposition.
- The aggregate assessment now delegates each transfer decision to this method, avoiding duplicated criteria and making the per-transfer result directly usable by host diagnostics.
- Extended the divergent lease/route regression to assert the transfer-level decision. Global journal and snapshot-store failures remain aggregate-wide conditions.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Tighten startup authority-route consistency against journal identity (2026-12-21)
- `authority_route_consistent()` previously accepted any lease and route that agreed with each other, even if both pointed to an owner/epoch unrelated to the journaled source or target.
- It now requires both observations to match the same journaled endpoint (source at the source epoch or target at the next epoch), in addition to being present and mutually consistent.
- Added a focused regression for a mutually matching but journal-unrelated authority/route pair. This is diagnostic-only and does not mutate authority or routing.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Aggregate startup journal integrity reporting (2026-12-21)
- Startup assessment now propagates journal recovery-required state, failure classification, first failing record index, and decoded sequence where available.
- Any unresolved journal recovery failure forces host inspection and makes the aggregate startup assessment inconsistent, even when the journal accepted no records into memory.
- Added a combined startup assessment test using a checksum-damaged journal record; the report preserves the corruption classification and record index.
- Behavior remains read-only. No automatic replay, truncation, repair, route update, or authority mutation.
- CI pending; no local build/test was run.

### Journal recovery diagnostics (2026-12-21)
- Added read-only recovery failure classification for store-read failure, corrupt/truncated record, global sequence discontinuity, transfer identity conflict, and invalid event progression.
- Recovery exposes the first failing 1-based record index and decoded sequence where available; successful recovery clears diagnostics. A valid interrupted prefix remains recoverable and appendable, while a damaged suffix fails closed.
- Added tests for sequence gaps, duplicate global sequence, truncated record after a valid prefix, transfer identity mutation, and a valid interrupted prefix.
- Recovery remains validation-only: no replay, repair, authority mutation, or route activation.
- CI pending; no local build/test was run.

### Fix control registry per-transfer unregister API (2026-12-21)
- CI exposed that unregister_transfer(session, transfer_id) had been placed on the interruption registry instead of RegionHandoffControlMessageRegistry, while the new bounded-registry test called the latter.
- Added the method to the correct control-message registry. It removes only the matching (session, transfer_id) entry and returns whether an entry existed.
- The previous commit's Windows and Linux mTLS builds failed at this compile error; unrelated CI jobs passed. This correction awaits exact-SHA CI.
- No local build/test was run. No PR/merge; master remains untouched.

# DWE-4.0 — Project Context and Continuity Notes

> Last updated: 2026-12-20  
> Repository: https://github.com/kawalaz/DWE-4.0  
> Purpose: durable technical context for continuing work across ChatGPT conversations.

This file is a maintained engineering summary, not a verbatim transcript of every conversation. It records confirmed project goals, decisions, implementation status, limitations, and the next actions. Update it whenever a milestone, architectural decision, or repository state changes.

## 1. Project vision

DWE (Distributed World Engine) is a standalone C++20 server-side foundation for a large-scale multiplayer game. The long-term design takes inspiration from networking and world technology used in RAGE, ForgeLight, and Frostbite.

Core direction discussed so far:

- Unreal Engine 5 is the planned game client and presentation/renderer layer; the server runtime is developed independently in this repository.
- PC is the initial target.
- Support a large persistent world and a high number of concurrent players.
- Distribute world simulation across multiple server processes/machines.
- Route player traffic to the server responsible for the relevant world region.
- Keep region ownership explicit and prevent two servers from authoritatively mutating the same region.
- Build replication, interest management, region migration, and load testing as first-class systems.
- Destruction and other expensive world simulation are long-term goals; do not imply they are already implemented.

The user is particularly focused on networking, replication, multi-server scaling, and practical architecture rather than only high-level descriptions.

## 2. Engineering and collaboration rules

These constraints should be followed in future work:

1. Preserve `master`. Implement work on focused feature/documentation branches.
2. Do not merge a PR, push work directly to `master`, close a PR, or create a PR unless the user explicitly asks.
3. Before continuing a milestone, inspect the current repository state, relevant branch, open PRs, and CI. Do not rely solely on this document for live GitHub state.
4. Distinguish implemented and verified behavior from proposals, host responsibilities, and future work.
5. Never claim that a build or test passed unless its result is actually available. A queued CI run is not a pass.
6. Prefer incremental, testable milestones. Update this document when important work is completed.
7. Do not describe an in-process coordinator as a production distributed transaction or claim exactly-once delivery without the necessary durable/idempotent design.
8. Keep the user informed about what was changed, the exact branch/commit, verification status, and remaining limitations.

## 3. Architecture and scope accepted in prior discussions

The accepted networking/world scope includes:

- Entity and World systems.
- Region authority and ownership.
- Replication manager.
- Spatial-hash-based interest management.
- Load tests targeting 128, 500, and 2,000 clients.
- Binary snapshot/delta codec.
- Quantization.
- DWEP packet limits and framing.
- Replication priorities and per-client bandwidth budgets.
- UDP transport tests.
- Region migration and state handoff.

The intended large-scale topology discussed by the user is a front-door/gateway or routing layer that directs a player to the server responsible for the relevant region or simulation responsibility. Avoid assuming that a single game server should handle every player and every world responsibility.

## 4. Milestone history and current implementation

### Earlier replication core

Prior work on feature branches covered the initial entity/world replication foundations, binary snapshot/delta encoding, quantization, packet fragmentation/limits, per-client priorities and bandwidth budgets, and early UDP loopback work.

A prior implementation report explicitly noted remaining gaps at that time: no complete integration into `Server::send`, no complete receive-side reassembly, no complete cross-machine region migration, and no confirmed local build/UDP test execution. Verify the current code before treating any of those items as resolved.

Prior conversation context reported PRs #17, #18, and #21 as merged. Current repository history confirms PR #21 merged into master as commit `1674f84291dd4f69a340d611472807072cbea5c1`.

### 0.6.0 — Multi-server region directory

The repository includes `WorldRegionDirectory`, which tracks region-to-server routing/ownership records and availability. Region migration coordination is present. Consult the current headers and architecture docs for exact API behavior.

### 0.7.0 — Region State Handoff (merged)

Merged to `master` by PR #21.

Relevant files include:

- `engine/world/include/dwe/world/RegionStateTransfer.h`
- `engine/world/include/dwe/world/WorldReplication.h`
- `tests/unit/RegionStateTransferTests.cpp`
- CMake test target `dwe_region_state_transfer_tests`

Implemented capabilities recorded in the repository:

- Deterministic region entity snapshots.
- Bounded snapshot transfer with manifest and chunks (DWRS v1).
- Limits: 65,536 entities, 4 MiB payload, 4,096 chunks, 1,024 bytes per chunk, and a 5,000 ms timeout (verify constants in source before changing).
- Snapshot metadata includes region/source/target/source epoch and sequence.
- Validation for invalid or duplicate entity IDs, enum ranges, region consistency, and non-finite numeric values.
- Receiver binds a transfer to its expected target, source, and source epoch; handles out-of-order chunks, duplicate semantics, timeout and resource limits.
- Incomplete or invalid transfers do not activate.
- Snapshot serialization avoids process-local entity handles.
- FNV-1a checksum is for accidental corruption detection only; it is not cryptographic authentication.

Important limitations: this milestone alone does not provide authenticated cross-process transport, final source freeze/catch-up, durable recovery, or distributed consensus/fencing.

### 0.8.0 — Coordinated Region Handoff (open PR #22)

Current branch: `feature/coordinated-region-handoff`  
Current head: `0af7a201ed86ba51ded9f638e5f16c2376e03132`  
PR: https://github.com/kawalaz/DWE-4.0/pull/22  
Base: `master` at `1674f84291dd4f69a340d611472807072cbea5c1`  
PR state at last check (2026-12-19): open, not merged, mergeable reported true.

Changes include:

- `engine/world/include/dwe/world/RegionHandoffCoordinator.h`
- `tests/unit/RegionHandoffCoordinatorTests.cpp`
- CMake registration for `dwe_region_handoff_coordinator_tests`
- Updates to `VERSION`, `CMakeLists.txt`, `README.md`, `CHANGELOG.md`, and `docs/architecture/world-replication.md`.

The coordinator joins snapshot staging with region migration in a host-driven state machine:

`Idle → Preparing → SnapshotStaged → SourceFrozen → FinalDeltaStaged → AuthorityCommitted → Activated`

It also supports pre-fence abort and retryable source release.

Key guarantees/expectations in the code:

- Snapshot metadata is bound to the exact region, source, target, source epoch, and snapshot sequence.
- Snapshot and final deltas are staged in an isolated target state; they must not be published as live state prematurely.
- The host callback must synchronously freeze all source mutations for the region.
- Final catch-up accepts only Delta batches with contiguous sequence numbers.
- Ownership is committed only after snapshot and final deltas are staged/sealed.
- Authority moves to the next epoch. After the authority fence, rollback to the old owner is forbidden.
- Target activation can be retried after authority commit.
- Abort is permitted only before the authority fence; source unfreeze can be retried.

Critical limitation: this is serialized in-process orchestration, not a distributed transaction. Host callbacks must provide real source freezing and atomic target publication. Authenticated cross-process transport, durable ownership leases, crash recovery, and distributed fencing/consensus are not implemented by this milestone.

CI at last check for head `0af7a201ed86ba51ded9f638e5f16c2376e03132`:
- GitHub Actions run 50470788418 (PR event): `queued`, conclusion null.
- Run URL: https://github.com/kawalaz/DWE-4.0/actions/runs/50470788418
- Therefore there is no verified CI pass recorded here.

## 5. Current repository snapshot (2026-12-19)

- `master` SHA: `1674f84291dd4f69a340d611472807072cbea5c1`.
- `master` version: `0.7.0`.
- PR #21 merged the 0.7.0 Region State Handoff milestone.
- PR #22 contains the 0.8.0 Coordinated Region Handoff work and remains open.
- Do not assume PR #22 is merged or that its CI has passed.
- A previous PR #20 (`feature/world-replication-scheduler`) was described in earlier work as stale/obsolete and overlapping newer implementation. Its current state was not re-verified in this update; check GitHub before taking any action. Do not close it automatically.

## 6. Next recommended engineering step

The next logical milestone is **0.9.0 — Inter-Server Handoff Transport**, but first verify and finish review of PR #22. Do not start by blindly adding another layer.

Before implementation:

1. Re-check PR #22, its review comments, and all CI runs. Resolve any failures before treating 0.8.0 as complete.
2. Inspect existing DWEP transport/framing, packet codecs, `ReplicationServerBridge`, `ReplicationSessionCoordinator`, authentication/session handling, and the current region transfer/handoff APIs.
3. Design an authenticated server-to-server protocol for handoff control, manifests, chunks, deltas, ACK/NACK, abort/status, and retransmission.
4. Define transfer IDs/idempotency, replay protection, sequence validation, bounded frame sizes, per-peer quotas, timeouts, retry limits, backpressure, and fairness.
5. Keep network I/O off the serialized world/control-plane thread; deliver validated events to the coordinator.
6. Define what happens when source or target disconnects or crashes during each handoff phase.
7. Do not claim durable recovery unless a real persistence mechanism is implemented. Do not claim consensus unless a real distributed coordination protocol exists.
8. Add tests for malformed frames, authentication failure, replay/duplicates, out-of-order chunks, missing ACK/retransmission, disconnects, timeouts, target outage, sequence gaps, and memory/resource bounds.
9. Update architecture documentation and this context file with actual implementation and test results.

## 7. Important design cautions

- A checksum such as FNV-1a is not authentication. Use a cryptographic integrity/authentication mechanism for untrusted network peers.
- A transport ACK does not by itself mean that state was durably applied or committed.
- Exactly-once effects generally require idempotency keys plus durable state/transactional handling; ordinary network delivery is not exactly once.
- A source freeze must stop every mutation path, not merely suppress outgoing replication.
- The target must not expose staged state until it is safe to activate atomically.
- If authority is committed but target activation has not completed, the old owner must not resume writes. Recovery needs an explicit durable design.
- Keep control-plane ownership decisions separate from high-volume replication data paths where practical.

## 8. How to resume in a new conversation

Start by reading this file, then verify live GitHub state. A useful continuation prompt is:

> Read `docs/PROJECT_CONTEXT.md` and inspect the live state of `kawalaz/DWE-4.0` (master, feature branches, PRs, and CI). Summarize what is confirmed, identify the next safe engineering task, and continue without merging or creating/closing PRs unless I explicitly ask.

When updating this file, preserve historical facts but mark superseded state with dates. Never silently rewrite an old queued/failed CI result as a pass; append the newer verified result.

---

## 10. Repository update — 2026-12-19 (after PR #35)

Live GitHub state was rechecked after the previous snapshot.

### Current master
- PR #35, `feature/tls-connection-runtime`, was merged at 2026-12-19T10:59:52Z.
- Current master SHA at the time of this update: `1f295f3f240e0a59dfce9505931e13ad85002d43`.
- This includes `OpenSslMtlsConnection`, a non-blocking TLS connection over an already-connected `TcpSocket`, using a custom BIO to avoid Windows SOCKET descriptor narrowing.
- The connection can incrementally drive handshake/read/write/shutdown and bind/unbind an authenticated peer identity.
- It is not a listener, multi-peer manager, or complete production control-plane service.

### CI state
- Master merge run #433: https://github.com/kawalaz/DWE-4.0/actions/runs/50479141107 — queued/in progress at the time checked; do not record as passed.
- PR #35 run #432: https://github.com/kawalaz/DWE-4.0/actions/runs/50479109754 — queued/in progress at the time checked.
- An earlier run #421 for an intermediate PR commit had Linux GCC, Linux Clang, Windows MSVC and mTLS jobs successful, with Linux GCC ASAN still in progress at the time checked. This is not a final green result for the merged head.
- Always re-check the latest master run before asserting CI success.

### Current feature branch
- Branch: `feature/tls-control-frame-channel`, created from the post-PR #35 master.
- Purpose: couple the TLS stream to the existing DWSC frame codec/decoder and add bounded outbound buffering.
- New files:
  - `engine/world/include/dwe/world/OpenSslMtlsControlChannel.h`
  - `engine/world/src/OpenSslMtlsControlChannel.cpp`
- The branch also updates CMake, extends the mTLS loopback test to verify bounded framed messages over TLS, and corrects this architecture document.
- Latest branch commit at this update: `75e9d08a7671af76a90f805becb8b6443610b1bc`.
- Latest CI run observed: #439, https://github.com/kawalaz/DWE-4.0/actions/runs/50479345746 — queued; no CI result yet.
- Earlier runs #435–#438 are also queued. Do not treat any as passed.
- No PR has been created for this branch. No merge has been performed by the assistant.

### Next safe work
1. Check CI for the latest branch commit and master merge.
2. Review and test `OpenSslMtlsControlChannel` behavior under partial TLS writes, WANT_READ/WANT_WRITE retries, queue byte/frame limits, malformed frames and TLS EOF with partial frame.
3. Add a non-blocking listener and bounded multi-peer connection manager with handshake deadlines and per-peer/global resource quotas.
4. Only then route authenticated decoded handoff/control events to the host's serialized world/control-plane thread. Keep socket I/O off the simulation thread.
5. Do not claim production-ready control plane, global backpressure, distributed handoff, durable recovery, or gameplay data-plane integration until implemented and tested.

---

## 11. Repository update — 2026-12-19 (after PR #36)

This section supersedes earlier current-state snapshots above. Historical sections remain for context; always prefer this section plus live GitHub state when resuming.

### Master and completed milestones
- PR #36, `Implement bounded mTLS control channel and frame handling`, was merged at 2026-12-19T11:04:37Z.
- Merge commit: `a7745b07e76fafab705bc1fd038d1978e7d45dcd`.
- Current master at this snapshot: `a7745b07e76fafab705bc1fd038d1978e7d45dcd`.
- This includes `OpenSslMtlsControlChannel`: bounded DWSC framing over mTLS, per-peer outbound frame/byte limits, non-blocking read/write pumping, and fail-closed behavior on malformed frame batches.
- Master CI run #444: https://github.com/kawalaz/DWE-4.0/actions/runs/50479610803 — completed with conclusion `success`. The mTLS OpenSSL job also completed successfully.
- PR #36 is merged and closed. Do not reopen or recreate it.

### Current feature branch: inbound multi-peer mTLS control plane
- Branch: `feature/tcp-mtls-control-plane-manager`, created from the post-PR #36 master.
- Purpose: add a server-side non-blocking TCP listener and bounded manager for multiple authenticated mTLS peers.
- New files:
  - `engine/world/include/dwe/world/OpenSslMtlsControlPlane.h`
  - `engine/world/src/OpenSslMtlsControlPlane.cpp`
  - `tests/unit/OpenSslMtlsControlPlaneTests.cpp`
- Modified:
  - `CMakeLists.txt`: includes the manager in optional `dwe_mtls` and registers `dwe_mtls_control_plane_tests`.
  - `docs/architecture/inter-server-control-plane.md`: records current manager capabilities and remaining work.
- Implemented manager behavior:
  - accepts inbound non-blocking TCP sockets up to `max_peers` and `max_accepts_per_poll`;
  - refuses to start unless the supplied SSL context requires peer certificates (`SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT`);
  - drives non-blocking server-side TLS handshakes and enforces a handshake deadline;
  - binds peer identity only after handshake via the existing URI-SAN allow-list registry;
  - pumps bounded DWSC channels, supports queueing by authenticated session, and accounts for global outbound queued bytes;
  - bounds decoded frame events/bytes per poll and leaves unread TLS data in the kernel when the output batch is full;
  - rotates the starting peer for reads to avoid fixed-order starvation;
  - closes malformed/disconnected peers and unbinds their authenticated identity.
- Threading contract: all manager methods are serialized on one dedicated control-plane I/O owner thread. Never call it from the world simulation thread. The SSL context, registry and identity map are caller-owned and must outlive the manager.
- The manager is inbound/server-side only. Outbound peer dialing, service supervision, durable event queue ownership, heartbeat policy, routing of Heartbeat/Status/Handoff semantics, and integration with `RegionHandoffCoordinator` are not implemented yet.
- `OpenSslMtlsControlPlaneTests.cpp` checks fail-closed TLS context requirements, listener startup and empty-poll behavior. The mTLS integration test now also exercises a complete loopback client-to-manager handshake, URI-SAN identity binding, client-to-manager DWSC delivery, manager-to-client queued delivery, and registry cleanup on disconnect.

### CI for the new branch
- The branch has triggered multiple CI runs while files were committed sequentially. Older runs for intermediate commits may be queued/in progress and are not evidence for the final head.
- Latest implementation/test commit at this update: `22c44d7c50be964e09489a35250e5c03de56e326`.
- Exact implementation-head CI run #? was not yet observed at the time of this note; re-check the branch HEAD and matching run before reporting any test result. The subsequent integration-test commit has exact-head run #50480154197 queued: https://github.com/kawalaz/DWE-4.0/actions/runs/50480154197. Do not claim the new manager builds or tests pass until its run completes successfully.

### Next safe work
1. Inspect the final manager implementation and run the exact-head CI. Fix compiler/test failures before extending the API.
2. Add a full loopback test using generated CA/client/server certificates: authenticate through the manager, verify the registry binding, exchange a DWSC frame, then disconnect and verify unbind.
3. Review round-robin fairness, handshake timeout behavior, global outbound queue accounting, per-poll inbound event bounds, and connection cleanup under ASAN/Windows.
4. Add outbound peer dialing as a separate step, with non-blocking connect completion before TLS handshake starts.
5. Add a supervised service loop and bounded event handoff to the serialized control-plane/world owner thread. Do not run socket/TLS I/O on the simulation thread.
6. Only after transport lifecycle is stable, route authenticated Heartbeat/Status/Handoff messages and integrate with region handoff.
7. Do not create a PR or merge unless explicitly requested.


### Follow-up verification note — 2026-12-19
- Exact branch head after adding the full loopback manager integration test: `22c44d7c50be964e09489a35250e5c03de56e326`.
- Exact-head CI run #50480154197: queued at last check; no build/test result is available yet.
- Master merge CI run #444 for PR #36 completed successfully: https://github.com/kawalaz/DWE-4.0/actions/runs/50479610803.


---

## Repository update — 2026-12-19: synchronized control-plane follow-up

### Branch synchronization
- The original `feature/tcp-mtls-control-plane-manager` diverged from master after PRs #37 and #38: it was 8 commits ahead and 3 behind.
- To avoid rewriting or force-updating the original branch, a replacement working branch was created from current master:
  - `feature/tcp-mtls-control-plane-manager-sync`
  - Base/master SHA: `707f98bd31b7a3471e42604bea6223d422c0664a`.
- The new branch is based directly on master and currently has 0 commits behind master. The original branch is intentionally retained unchanged as a backup.
- Changes were transplanted as focused patches, not by copying stale whole files.

### Changes carried forward and review fixes
- mTLS CI now runs all matching tests using `ctest -R 'dwe_mtls.*_tests'`, including the control-plane manager test.
- `ServerControlFrameDecoder::feed` accepts an optional per-call frame budget.
- Both zero-payload and nonzero-payload completion paths enforce the effective per-call budget.
- `ServerControlFrameDecoder::feed_some` consumes only the prefix needed to complete the remaining frame budget and reports the exact consumed byte count. The channel retains the unread suffix in a per-peer buffer capped by one 16 KiB TLS read, drains it before reading more, and clears it on close. This preserves throughput while preventing valid bursts from being treated as malformed input.
- The manager passes its remaining per-poll frame budget to the channel.
- Added decoder coverage for strict per-call budgets and resumable prefix consumption across two non-empty frames.
- Added an mTLS loopback burst test: 40 client-to-manager frames with a 16-frame event budget must drain across polls without disconnecting the authenticated peer.
- The existing manager round-robin peer read order remains inherited from master.

### Current verification
- Current branch is `feature/tcp-mtls-control-plane-manager-sync`, based directly on master SHA `707f98bd31b7a3471e42604bea6223d422c0664a`; the original divergent branch remains untouched as a backup.
- Re-check the exact current branch HEAD and matching CI run before reporting build/test results. Earlier runs #50480704543 and #50480855094 belong to intermediate heads and are not sufficient.
- No local build has been run through this workflow; only GitHub Actions can currently establish CI results.
- No PR has been created and no branch has been merged.

### Next steps
1. Inspect exact-head GitHub Actions and fix failures.
2. Review burst backpressure, SSL partial reads/writes, EOF/truncation, and event accounting.
3. Once CI is green, open a PR only when the user explicitly asks.
4. Then implement outbound peer dialing as a separate step, followed by service supervision and Heartbeat/Status/Handoff routing.


### Latest verification snapshot
- Branch head before this note: `00d6ed420e5db063f0567422992ddecf61228bff`; exact-head CI run #50481016188 was queued.
- Since that run, the decoder gained resumable prefix consumption and the TLS channel gained a bounded 16 KiB pending-wire suffix buffer. The mTLS loopback burst test now flushes 40 frames before polling with a 16-frame event cap.
- Re-check the exact HEAD after this documentation commit; the queued run above does not validate the later code.


---

## Repository update — outbound mTLS peer dialing

### Branch and baseline
- New work branch: `feature/tcp-mtls-outbound-peer-dialing`.
- Based on master commit `3fc4cf998f8967b4cfc88f7e314e7d3b16ecb78c`, which is merge commit for PR #39 (the resumable bounded-input work).
- Previous synchronization branch `feature/tcp-mtls-control-plane-manager-sync` is now fully contained in master and remains untouched.

### Implementation in progress
- `OpenSslMtlsControlPlane` now has a constructor accepting separate server and client SSL contexts. The original constructor remains source-compatible and creates an inbound-only manager.
- Added `connect_peer(host, port, expected_server, server_name, session, error)`:
  - starts non-blocking TCP connect through `TcpSocket`;
  - tracks pending dials within the existing peer capacity;
  - completes connect during `poll()` before constructing a client-role TLS channel;
  - applies separate TCP connect and TLS handshake deadlines;
  - binds the remote certificate identity only after successful mTLS;
  - rejects and unbinds a certificate whose allow-listed `ServerID` differs from the requested target;
  - rejects duplicate outbound/authenticated target ServerIDs.
- Inbound listener and outbound sessions share the same bounded peer lifecycle, frame queues, event budgets, registry and poll thread ownership.
- DNS resolution in `TcpSocket::connect` is synchronous; callers must invoke `connect_peer` only from the dedicated control-plane I/O owner thread, never the world simulation thread.

### Tests added
- Manager initiated outbound loopback mTLS dial against a second manager.
- Both ends must authenticate and exchange DWSC frames in both directions.
- Closing managers must clear both registry bindings.
- Wrong expected ServerID must be rejected even when the certificate chain and URI SAN are otherwise valid.
- Inbound-only legacy constructor must reject outbound dialing without a client SSL context.

### Verification status
- This branch is still in progress. Re-check the exact HEAD and GitHub Actions before claiming build/test success.
- No local build has been run through this workflow.
- No PR has been created and no merge has been performed.

### Next steps
1. Review constructor/API compatibility, connect completion, failure cleanup and expected identity mismatch.
2. Run exact-head CI and fix compiler/test failures.
3. Add reconnect/backoff and outbound dial scheduling only after the single-dial lifecycle is stable.
4. Then move to service supervision and bounded event handoff; do not route Heartbeat/Status/Handoff semantics until transport lifecycle is stable.


---

## Repository update — reconnect policy and ControlPlaneService preparation (2026-12-19)

### Master baseline
- Outbound mTLS peer dialing was merged by PR #40.
- The current master baseline for this work is `4b2bc13264d53b3af2d7f740e560211be5d5a390`.
- The former `feature/tcp-mtls-outbound-peer-dialing` branch is now 9 commits ahead and 1 behind because its outbound-dialing base was merged into master. Do not merge that stale branch wholesale.

### New working branch
- Branch: `feature/mtls-control-plane-service`.
- Created directly from the post-PR #40 master baseline above.
- Reconnect policy foundation was transplanted as focused files/changes:
  - `engine/world/include/dwe/world/OutboundPeerReconnectPolicy.h`
  - `tests/unit/OutboundPeerReconnectPolicyTests.cpp`
  - CMake registration under `DWE_WITH_MTLS`.
  - Architecture documentation now describes the policy as a scheduling primitive, not a running service.
- The policy provides per-ServerID retry state, capped exponential backoff, deterministic bounded jitter, optional attempt limits, one-shot due retry consumption, and reset/forget operations.

### Verification
- The reconnect-policy source branch's exact HEAD `ee0f6e6df299555c4fb54ae20e7d8a2d4dcb5716` passed exact-head CI run #50483553818: mTLS OpenSSL, Linux GCC, Linux Clang, Windows MSVC and Linux GCC ASAN all succeeded; experimental GNS was skipped.
- On this new branch, exact HEAD after transplant: `16f26a9bb6fce584784bfae89c840079564ea7b1`.
- Exact-head CI run #50484026409 was queued at the last check. Do not claim this new branch passes until this run completes successfully.
- No local build was run. No PR was created and no merge was performed.

### Next implementation step
- Build a supervised `ControlPlaneService` around `OpenSslMtlsControlPlane` with a dedicated I/O thread, bounded cross-thread command/event handoff, deterministic shutdown, endpoint configuration, and retry scheduling.
- Before automatic retry is enabled, distinguish transient transport failures from permanent configuration/certificate/identity failures. A wrong authenticated ServerID or invalid local TLS identity must not enter an unlimited retry loop.
- Keep all control-plane manager methods on the service's single I/O owner thread; never run DNS/TCP/TLS operations on the world simulation thread.
- Do not route Heartbeat/Status/Handoff semantics until service lifecycle and bounded event handoff are tested.
- Do not create a PR or merge unless explicitly requested.


### ControlPlaneService implementation update (2026-12-19)
- Added `engine/world/include/dwe/world/ControlPlaneService.h` and `engine/world/src/ControlPlaneService.cpp`.
- Added bounded producer command queue (connect/send), dedicated manager I/O thread, bounded FIFO event drain, and manager close on the I/O owner thread.
- Event capacity is validated to reserve a worst-case poll batch (`max_events_per_poll + 2 * max_peers`) plus one full command batch, preventing silent loss of command-rejection and manager events under queue backpressure.
- Default service event capacity is 4096; it was raised to reserve manager poll batches plus one heartbeat-timeout event per peer. Callers using larger manager limits must raise it accordingly.
- Added `tests/unit/ControlPlaneServiceTests.cpp` for null-manager startup rejection and invalid queue budget validation; registered under optional `DWE_WITH_MTLS` test target.
- Listener setup is expected before `start()`; `stop()` closes the manager on the I/O thread and the service instance is terminal after stop.
- Current branch HEAD before this documentation update: `a03ad78958da422aeffff34bc9275344b6602fc6`; exact-head CI run #50484529483 was queued (GCC, Clang, Windows MSVC, ASAN and OpenSSL jobs). Do not report the new service implementation as CI-green until an exact final HEAD run succeeds.
- Concurrent master activity added a separate `ControlPlaneService.cpp` and test but did not add the public header or CMake integration. Current branch is 9 ahead / 2 behind master; do not merge blindly. Review/reconcile the two master commits before PR creation.
- No local build was run. No PR was created and no merge was performed.


### ControlPlaneService review update (2026-12-19)
- Reviewed the service worker lifecycle and found that an unexpected exception could end the worker while leaving `started_` true. That could make `running()` report a live service and allow producers to enqueue commands with no consumer.
- Added `worker_exited_` state. The worker now closes the manager on its owner thread, marks itself exited, rejects later commands, and emits a `WorkerFailed` event when event capacity permits.
- `stop()` now joins an already-exited worker as well as a running one, and stop-before-start is terminal. This avoids leaving a joinable thread behind after an independent worker failure.
- Clarified API semantics: a successful `connect_peer()` or `queue()` return means only that the command entered the bounded queue; later network rejection is delivered as `CommandRejected`. Commands still pending when stop begins are cancelled.
- Expanded `ControlPlaneServiceTests.cpp` to cover valid manager startup, duplicate start rejection, shutdown, terminal restart rejection, stop-before-start, and event-capacity validation using a real manager object with no configured TLS context.
- Updated `docs/architecture/inter-server-control-plane.md` to reflect worker failure and cancellation semantics.
- Latest branch HEAD observed: `f0a39733b84006b95a4a863106ea7b6fb671fc20`. Exact-head CI run #50485391609 was queued at the last check; earlier runs for commits `961d207` and `ab25f63` were still in progress. Re-check the exact latest head and its CI before claiming a pass.
- Latest compare observed: 19 commits ahead and 2 behind master; master SHA `99c5bc7713e5ef9aa064345d00d0015f0228f35c`. Do not merge blindly; reconcile the two master-side ControlPlaneService additions before any PR.
- No local build was run. No PR was created and no merge was performed.

### Next safe steps
1. Wait for exact-head CI for the latest branch commit and fix any failures.
2. Add a real service-level loopback mTLS integration test (not only the existing direct manager tests).
3. Review queue backpressure and stop semantics under concurrent producers/consumer; add stress coverage.
4. Integrate `OutboundPeerReconnectPolicy` only after the manager can distinguish transient transport failures from permanent TLS identity/configuration failures.
5. Reconcile master divergence by comparing the independently added `ControlPlaneService.cpp` and test changes before opening a PR. Never merge directly to master without explicit user approval.


### Service loopback integration coverage (2026-12-19)
- Extended the existing generated-certificate mTLS integration test to run a real `ControlPlaneService` with a preconfigured loopback listener and a separate outbound client manager.
- The test drives both ends until mutual TLS authentication, verifies the service's authenticated-peer event and registry binding, sends a DWSC frame from client to service, queues a response through the service API, verifies delivery at the client, then closes the client and stops the service to verify registry cleanup.
- This exercises the service's actual I/O worker and command/event handoff; it is stronger than the standalone service lifecycle test, but still does not replace concurrent-producer stress tests or fault-injection for worker exceptions.
- New test commit: `10204238d5f8a2f62bafccc534608b8e0b9b095d`; limits alignment follow-up: `0e1d28398f435fae9b6f7e8fb6994a1c088e82e7`.
- Exact-head CI for `0e1d28398f435fae9b6f7e8fb6994a1c088e82e7`: run #50485493069 queued at last check. No CI result is available yet.


### ControlPlaneService command memory bound (2026-12-19)
- Added `ControlPlaneServiceLimits::max_command_bytes` (default 8 MiB) to cap aggregate retained command memory across both queued and currently executing batches, in addition to the item-count capacity.
- Command accounting includes fixed variant/object overhead plus retained connect host/server-name strings or frame payload bytes. Accounting is captured before command execution so moving the server name into the manager does not leak the byte budget.
- `queue()` rejects frames that exceed the configured DWSC payload limit (12-byte header included in the frame maximum) before accepting the command.
- Added unit coverage that starts a service with a 1-byte command budget and verifies connect/frame commands are rejected.
- Implementation commits: `a2649cc3e584bad9eda348c79b97fdaa69a20fdd`, `0e344a28130c8fb1bd20103e745c2f923dab2510`, `c7b029d27cbf193825505137486f4d9b7b6a4602`, `c1ae015dc677e960851c28aee29b60fd11c81da8`.
- CI for exact implementation head `c1ae015dc677e960851c28aee29b60fd11c81da8` is run #50485818767, queued at last check. Documentation commits after it require a newer exact-head run.
- No local build was run. No PR or merge was performed.


### CI regression note (2026-12-19)
- An earlier loopback-test commit `e41758d2dad7f605b34f9e4082e366c8bf86bcf1` failed only the mTLS integration test because the temporary service test attempted to connect using an intentionally invalid port/expectation (`dwe_mtls_tests`: `reject an invalid service endpoint without affecting the worker`). GCC, Clang, MSVC and ASAN jobs passed for that obsolete head.
- The faulty temporary test block was replaced in commit `10204238d5f8a2f62bafccc534608b8e0b9b095d` with an actual outbound loopback mTLS client, valid ephemeral listener port, authentication checks and bidirectional frame exchange. A later follow-up passes the explicit plane limits into the service in `0e1d28398f435fae9b6f7e8fb6994a1c088e82e7`.
- Current branch head at this note: `03b6f26aa931e1063a442a3187bd39cafa8dce00`; exact-head CI run #50485858116 is queued. The corrected test is not yet verified by a completed exact-head CI run.


### Concurrent ControlPlaneService hardening (2026-12-19)
- Fresh exact-head CI for `8322025e96f0edd8d075285c5881cafec7a73dc7` passed in run #50485893543: Linux GCC, Linux Clang, Windows MSVC, Linux GCC ASAN and mTLS OpenSSL jobs succeeded; experimental GNS was skipped.
- Review found the command item-count limit only counted `commands_` (waiting commands), not the worker-owned batch after swap. The byte budget already covered queued plus in-flight commands, but count semantics did not. Added `pending_command_count_` so the configured count bound covers both queued and in-flight commands.
- Expanded `ControlPlaneServiceTests.cpp` with four concurrent producers and a concurrent event consumer, checking one rejection event per accepted command; also added shutdown while producer threads are submitting and post-stop rejection checks. Tests use an unconnected session to avoid external network timing.
- Updated architecture docs to state the default 1024-command aggregate bound.
- New changes are committed sequentially on `feature/mtls-control-plane-service`. Exact-head CI has not yet been checked for these new commits. No local build was run. Branch remains divergent from master (35 ahead / 2 behind at the last comparison); do not merge blindly or create a PR without explicit request.


### ControlPlaneService event memory budget (2026-12-19)
- Previous exact-head concurrency stress CI passed: run #50486539568 for 74a483ed44332b5c90a6b5cc077fdd4ad45419e9 (GCC, Clang, MSVC, ASAN and mTLS OpenSSL; experimental GNS skipped).
- Added ControlPlaneServiceLimits::max_event_bytes default 8 MiB and pending_event_bytes_ accounting. The budget counts event object storage, frame payload vector capacity and message string capacity.
- Startup reserves bytes for the worst-case manager poll batch (max_event_bytes_per_poll plus manager/service event object overhead), one command rejection per command capacity (diagnostics capped at 512 bytes), and one worker-failure event. It also validates corresponding event count capacity and overflow-safe arithmetic.
- Manager poll results are converted/accounted as a complete batch before enqueue; no partial batch is intentionally retained if accounting fails. drain_events releases the exact accounted capacity as events leave the queue.
- Command byte accounting now uses string/vector capacities rather than sizes, so preallocated buffers cannot bypass the configured budget. Diagnostic truncation replaces oversized strings to release their prior allocation.
- Added startup rejection test for an undersized event budget and made the concurrent test failure counter atomic (removes a test-side data race).
- Exact-head CI for the new event-budget changes is pending; no local build was run. Branch remains feature/mtls-control-plane-service; no PR or merge created.


### Final review of event-budget change (2026-12-19)
- Final review tightened overflow-safe arithmetic for command capacity and the worker wake predicate, ensuring it does not spin when the event-count reservation is unavailable.
- The manager-poll reservation includes both the manager result vector and converted service-event storage, plus the bounded message allowance. Poll batches are inserted atomically after full accounting.
- Added a test where an empty frame has a preallocated 2 MiB vector capacity; it must be rejected by a 1 MiB command budget even though its logical payload size is zero.
- Latest branch HEAD before this note: 997168f9e4cb2ef016dd570d18a7a38740e6d506; CI run #50487370169 was queued for the preceding test update. Current exact-head CI must be checked after this documentation/context commit.
- Current comparison at the time of review: branch is 56 commits ahead and 2 behind master. Do not merge automatically.



### Outbound connection failure lifecycle (2026-12-19)
- Exact event-budget CI run #50487407191 completed successfully: Linux GCC, Linux Clang, Windows MSVC, Linux GCC ASAN and mTLS OpenSSL jobs passed; experimental GNS was skipped.
- Review found that the manager emitted `PeerDisconnected` only for authenticated sessions. Outbound TCP/TLS attempts that failed before authentication were silently removed, so a service-level reconnect scheduler would miss them.
- Added `PeerConnectFailed` to manager and service event types. It carries the attempted session, expected `ServerID`, and a conservative `retryable` flag. TCP connect failure/timeout and TLS handshake timeout are retryable; TLS handshake/protocol/identity validation failures are treated as permanent. Inbound unauthenticated failures remain silent.
- Authenticated disconnects continue to emit `PeerDisconnected`. The worst-case event reservation remains bounded by the existing per-peer lifecycle-event allowance.
- Extended the outbound identity-mismatch integration test to assert that the manager emits a permanent (non-retryable) connection-failure event.
- Latest implementation commits: `9229c6a79d1dbbde1e2190d51361ad1b24d21ab4`, `f4c341985cabd5faaeb1fac9243fdaa1438e5a89`, `7928aa780ee3e1f8694e70c2f3bfd3ece082a547`, `995a9f6fae84e9546eec50dc1b7e371e318c17e4`, `d50a03750016c00aca61e6967da429982c4831ea`, `162c2921421b3a0fbb1ba02d9175dfc4e2f59d71`, `8769104e0379db81d207214413553d742a6a3dc6`.
- Exact-head CI for the new event changes is not yet verified. No local build was run. No PR or merge was created.
- Next: integrate the existing `OutboundPeerReconnectPolicy` into `ControlPlaneService`, retaining desired outbound endpoint configuration and session-to-ServerID ownership only on the I/O thread; retry only events marked retryable and reset state on outbound `PeerAuthenticated`.


### ControlPlaneService reconnect integration (2026-12-19)
- `ControlPlaneServiceLimits` now carries `OutboundPeerReconnectLimits`; invalid retry settings reject service startup.
- A successful `connect_peer()` command registers a bounded desired outbound endpoint keyed by `ServerID`. Desired endpoints and active session IDs for those peers (whether the connection was initiated inbound or outbound) are owned exclusively by the service I/O thread.
- Authenticated outbound `PeerDisconnected` events schedule capped exponential retry with deterministic bounded jitter. Successful outbound `PeerAuthenticated` resets retry history. Pre-authentication `PeerConnectFailed` schedules a retry only when the manager marks the failure retryable.
- Immediate TCP connect errors and temporary peer-capacity exhaustion are classified retryable; invalid TLS context, TLS handshake/protocol errors, and identity mismatch are permanent. TLS handshake timeout and in-progress TCP connect timeout are retryable.
- Automatic retries are consumed once on the I/O thread; immediate retry failures schedule the next backoff. Desired peer count is bounded by `max_peers`, and the set is cleared on shutdown. There is not yet a per-peer remove/disable API; service stop clears all desired peers.
- Added a loopback mTLS service test that authenticates an outbound desired peer, closes the acceptor, observes disconnect/registry cleanup, restores the listener, and verifies automatic redial plus reauthentication.
- Latest implementation commits include `37a2b995b7097f6c858878c4aae2325d6ed5f1ab`, `d7322cab5dff57b824abaec7fbb42a026bc912e4`, `24597c7346209d58e241e2b050492956afcda172`, `a53f98258b5a17a92acab9a0492e8ebd1cce37ba`, `13e2df97f1a448be522e55e059de4e5000ea7b79`, `5a684d2c80025f62663f55356384c08b01a1e895`.
- Exact-head CI is pending; no local build was run. No PR or merge was created.
- Next review: validate reconnect integration under exact-head CI, add retry exhaustion/permanent-failure coverage if needed, and review how the host configures/removes desired peers before moving to service health/supervision.


### Desired-peer endpoint memory bound (2026-12-19)
- Added `ControlPlaneServiceLimits::max_desired_peer_bytes` (default 1 MiB) to bound retained desired endpoint configuration independently of the transient command queue.
- Accounting includes the map key/value entry overhead and retained host/server-name string capacities; replacement subtracts the old retained capacity before adding the new one, with overflow-safe arithmetic.
- Added a unit test that submits a peer under a 1-byte desired-endpoint budget and verifies worker-side rejection.
- Exact-head CI is pending; no local build was run.


### Reconnect defaults and endpoint bounds (2026-12-19)
- `OutboundPeerReconnectLimits::max_attempts` now defaults to 10; setting it explicitly to 0 retains the opt-in unlimited retry mode.
- Added policy unit coverage for the finite default retry budget.
- `ControlPlaneServiceLimits::max_desired_peer_bytes` defaults to 1 MiB and bounds retained endpoint host/name capacities plus map-entry storage, independently of the transient command queue.
- Added service unit coverage for rejection when desired endpoint memory exceeds that budget.


### Explicit desired-peer removal (2026-12-19)
- Added `OpenSslMtlsControlPlane::close_peer(session)` for administrative session closure without reporting an unexpected disconnect.
- Added bounded `RemovePeerCommand` and asynchronous `ControlPlaneService::remove_peer(ServerID)`.
- Successful removal deletes the retained desired endpoint, updates endpoint-byte accounting, forgets reconnect/backoff state, closes the active session if present, and emits `PeerRemoved`. Unknown peers emit `CommandRejected`; an empty ServerID is rejected before queueing.
- Removal cancels both active sessions and pending scheduled retries, without shutting down the whole control-plane service.
- Added service unit coverage for invalid/unknown peer removal and loopback mTLS integration coverage for closing an authenticated peer, registry cleanup, and absence of automatic reauthentication after removal.
- Updated architecture docs to clarify that reconnect policy belongs to the service; the host remains responsible for event consumption, operational health monitoring, config reload, and coordinated shutdown.
- Exact-head CI is pending; no local build was run.


### Reconnect deadline overflow hardening (2026-12-19)
- Reconnect limits now reject maximum delays that cannot be represented by the steady clock's duration, preventing unsafe duration conversion.
- Scheduling uses a saturating deadline at `TimePoint::max()` when the requested delay would cross the clock's representable range.
- Added policy tests for unrepresentable configuration and near-maximum clock deadlines.
- Branch HEAD before this update: `6064ab13e7bf2470c5df98e2789a655c802c7f65`; latest CI run #50489952395 passed all configured jobs (GCC, Clang, MSVC, ASAN, and mTLS OpenSSL; experimental GNS skipped). The new overflow-hardening commits require a fresh exact-head CI run.
- Current branch comparison before this update: 106 commits ahead and 2 behind `master`. No local build was run; no PR or merge was created.


### ControlPlaneService health snapshot (2026-12-19)
- Added thread-safe `ControlPlaneService::health()` and `ControlPlaneServiceHealth`.
- Snapshot reports lifecycle flags (started/stopping/stopped/worker_exited), worker failure state and diagnostic, uptime, queued/pending command counts and retained command bytes, queued event count and retained event bytes, and last-published desired/active peer counts.
- Queue and lifecycle fields are copied under the service mutex. Desired/active peer counts are published by the I/O owner thread; they are an operational snapshot, not direct access to manager internals.
- Uptime is frozen at worker exit and remains stable after shutdown. The host still owns alert thresholds, event consumption, configuration reload, and coordinated shutdown.
- Added unit assertions for healthy-running and clean-stopped snapshots; updated the inter-server control-plane architecture document.
- The previous exact-head reconnect deadline CI run #50490653548 passed (GCC, Clang, MSVC, ASAN, and mTLS OpenSSL; experimental GNS skipped).
- Health snapshot changes are committed after that run and require fresh exact-head CI. No local build was run. No PR or merge was created.


### ControlPlaneService lifecycle correction and reconnect health metrics (2026-12-19)
- Fresh CI exposed a health snapshot test failure: `health snapshot reports clean terminal shutdown`. `stop()` cleared `started_`, but the health contract/test treats this field as “successfully started at least once”; `running()` already checks `stopping_` and `worker_exited_`. Removed that reset so terminal snapshots preserve the historical started flag while correctly reporting `stopped=true`, `worker_exited=true`, and `running() == false`.
- Added owner-thread-only `OutboundPeerReconnectPolicy::scheduled_retry_count()` and `exhausted_peer_count()` gauges.
- Extended `ControlPlaneServiceHealth` with:
  - `reconnect_attempts`: cumulative retry dials actually dispatched (does not include the initial dial);
  - `successful_reauthentications`: cumulative successful authentication events for peers with prior retry history;
  - `scheduled_retries`: current number of peers with a pending retry deadline;
  - `peers_with_exhausted_retries`: current number of peers whose retry budget is exhausted.
- Retry counters/gauges are read on the I/O owner thread and published under the service mutex; `health()` only reads the published snapshot. Current gauges are cleared at worker shutdown while cumulative counters remain available.
- Added policy gauge tests and service health zero/terminal-state assertions. Architecture docs now define metric semantics.
- CI for the health snapshot implementation/test/docs commits failed only in the mTLS OpenSSL job because of the `started_` lifecycle mismatch; GCC, Clang, MSVC and ASAN passed. The lifecycle correction is committed as `745dc...`. The reconnect-metrics implementation and tests/docs follow in commits `e9706eab`, `19ba29a9`, `ed90f34c`, `557592cb`, `2caf8430`, and `fe7c28cd`.
- Exact-head CI for the correction and reconnect metrics is pending. No local build was run. No PR or merge was created; master was not changed.


### Reconnect metrics integration verification coverage (2026-12-19)
- Added explicit `<cstddef>` include for reconnect policy gauge return types.
- Extended the real loopback mTLS reconnect integration test: after authenticated disconnect it asserts one currently scheduled retry and zero dispatched retry attempts; after redial/reauthentication it asserts one retry dial, one successful reauthentication, and zero scheduled/exhausted peers.
- Commits: `da34f2e06b8350472b89da7d31626725d7b3aac6`, `e5151c7e002752f912a3cf8239937104ca121dd8`.
- CI for these changes and the exact branch HEAD still needs verification. No local build was run. No PR or merge was created; master was not changed.


### Per-peer ControlPlaneService health snapshots (2026-12-19)
- Added `ControlPlanePeerState` and `ControlPlanePeerHealth`, plus thread-safe `ControlPlaneService::peer_health()`.
- The snapshot is sorted by `ServerID` and reports each desired outbound peer as `Connecting`, `Connected`, `RetryScheduled`, `RetryExhausted`, or `Failed`, with current session ID, retry attempt count, and remaining backoff.
- The worker publishes the vector under the service mutex; callers only copy the published snapshot and never inspect worker-owned maps. The vector is cleared at terminal shutdown.
- Added worker-owned authenticated-session tracking to distinguish a TCP/TLS connection in progress from a fully authenticated peer. It is cleared on disconnect, pre-authentication failure, explicit removal, and shutdown.
- Extended the loopback mTLS reconnect integration test to verify `RetryScheduled` after disconnect and `Connected` after reauthentication; service unit tests verify empty initial and terminal snapshots.
- Commits: `1c13bc2bbac5fc2118133b46ec6c3de466edfc6f`, `20f46424dc221779b4edbf3bd7264e33acff6ca1`, `3d23b365ed0d4f6994cb94f043170cb3db05a300`, `e61c7124178b8bf8e305ecdd8960cb7fa78676b7`.
- CI for these changes is pending. No local build was run. No PR or merge was created; master was not changed.


## Heartbeat/liveness milestone (2026-12-19)

- Added `ControlPlaneHeartbeatMonitor` in `engine/world/include/dwe/world/ControlPlaneHeartbeat.h`. It tracks every authenticated inbound and outbound session in a bounded per-peer table using monotonic time.
- Heartbeat payload is fixed at 9 bytes: type byte (`0` ping / `1` pong) plus a non-zero 64-bit big-endian sequence. Each peer has at most one outstanding ping; matching pongs clear it. Malformed payloads, unsolicited/mismatched pongs and replayed/non-increasing ping sequences are rejected.
- `ControlPlaneService` sends pings every 5 seconds by default, answers valid pings, consumes matching pongs and closes peers that miss the 15-second default response deadline. Both durations are configurable; startup validates duration range and requires heartbeat capacity at least as large as the manager peer limit.
- Heartbeat frames are internal: they are not forwarded to host consumers, and `ControlPlaneService::queue()` rejects host-submitted Heartbeat frames because the kind is reserved for liveness.
- Liveness timeout is surfaced as `PeerDisconnected`; desired outbound peers enter the existing bounded reconnect policy. Thread-safe `health()` exposes cumulative `heartbeat_timeouts`.
- Event count/byte reservations include one additional timeout event per peer. This keeps synthetic liveness disconnects inside the service's existing bounded event budget.
- Added `tests/unit/ControlPlaneHeartbeatTests.cpp` and CMake registration. Expanded the real loopback mTLS service integration test: the client responds to service pings, then deliberately stops responding and the service must publish a heartbeat timeout and close the peer. Unit tests cover scheduling, peer bounds, ping/pong payload, sequence validation, replay rejection, and timeout.
- Exact-head CI for this heartbeat implementation is pending; no local build was run. Re-check the latest branch HEAD and Actions before claiming success.
- Production alerting, certificate revocation, durable handoff ACKs, ownership leases and crash recovery remain separate work.
- No PR or merge has been created; master remains untouched.


### Control-plane queue diagnostics (2026-12-19)
- Extended `ControlPlaneServiceHealth` with lifetime `command_admission_rejections` and `command_execution_rejections` counters plus `event_queue_high_watermark` and `event_bytes_high_watermark`.
- Admission rejections count `push_command()` refusal due to lifecycle state or bounded command count/byte limits. Worker execution rejections count accepted commands later rejected by the I/O owner (e.g. unknown desired peer or failed outbound setup).
- Event high-water marks capture the maximum queued event count and accounted retained event bytes observed during the service lifetime. They complement, and do not replace, current queue gauges.
- Updated unit coverage for pre-start rejection, bounded admission rejection, worker-side rejection, and event queue peaks.
- Implementation commits: `f29c14b`, `463a2a9`, `ff3d141`. Exact-head CI is pending; no local build was run. No PR or merge was created; master remains unchanged.


---

## Repository update — per-peer connection diagnostics (2026-12-19)

- Extended `ControlPlanePeerHealth` with per-peer disconnect, pre-authentication connect-failure and heartbeat-timeout counters.
- Added latest failure category, retryability, bounded diagnostic message and age since the last failure.
- Diagnostics are owned by the service I/O worker and included in the existing sorted, mutex-published peer snapshot; explicit removal and shutdown clear per-peer history. The diagnostics map is bounded by the desired-peer table; failed submissions for arbitrary unknown ServerIDs do not allocate retained per-peer entries.
- Added loopback mTLS reconnect coverage asserting a disconnect is classified and published as retryable.
- Limitation: the control-plane manager does not yet provide detailed TLS alert or certificate-verification failure text, so pre-authentication diagnostics currently distinguish retryable versus permanent failures, not exact TLS causes.
- Implementation commits: `e0b2095` (public snapshot types), `dea4011` (worker tracking), `6237600` (test), `644f502` (architecture documentation).
- Exact-head CI is pending; do not treat this milestone as verified until the latest branch run completes.


---

## Repository update — structured TLS failure diagnostics (2026-12-19)

- Added `ControlPlaneFailureReason` to outbound pre-authentication failure events: TCP connect/timeout, TLS handshake/timeout, certificate verification, peer certificate policy, peer identity, protocol, transport closure, resource limit, and unknown.
- `MtlsIoResult` captures the OpenSSL SSL error class, OpenSSL error-queue code, native socket error, and X.509 verification result before the TLS connection is closed.
- The manager propagates bounded failure details through `PeerConnectFailed`; identity mismatch reports `PeerIdentity` with diagnostic text. Authenticated `PeerDisconnected` events also preserve protocol/transport removal reasons where known, so peer health distinguishes those causes from a generic remote disconnect. Heartbeat timeout is a distinct reason; authenticated protocol violations are not automatically retried, while transient transport loss remains retryable.
- `ControlPlaneService` carries these details into its event stream and per-peer health snapshot, retaining immediate dial rejection messages as well.
- Added an integration assertion for structured outbound identity-mismatch diagnostics.
- Diagnostic fields contain codes and bounded text only; no certificate/private-key material is exposed. Exact-head CI is pending; no local build was run.


### CRL-based mTLS certificate revocation (2026-12-19)

- Added optional `OpenSslMtlsConfig::revocation_list_file`. When set, the PEM CRL bundle is loaded into the SSL context's certificate store and OpenSSL CRL checking is enabled for the verified chain (`X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL`).
- CRL loading or verification-policy setup failure rejects context configuration; a certificate listed in the applicable signed CRL is rejected during TLS handshake. Empty CRL path preserves the prior trust-chain-only behavior, so deployments requiring revocation must configure the CRL on both client and server contexts.
- Added test-side CA-signed CRL generation, a mutual-TLS handshake test that verifies a revoked peer certificate is rejected, and a missing-CRL test proving required revocation data cannot silently fall back to trust-only validation.
- OCSP, live CRL/context reload, and automatic termination of already-authenticated sessions are not implemented. CRL freshness/distribution and coordinated context replacement remain host/deployment responsibilities.
- Exact-head CI for this milestone is pending. No local build was run. No PR or merge was created; `master` remains untouched.


---

## Repository update — 2026-12-19 (TLS context rotation verified)

This update supersedes the earlier CRL and TLS-context-rotation CI status notes above.

- Current working branch: `feature/mtls-control-plane-service`.
- Branch head before this documentation update: `2cec38b21cb9c5fa5be8edce6f03b46d7435dad6`.
- `master` was rechecked at `99c5bc7713e5ef9aa064345d00d0015f0228f35c`; no master changes were made.
- CRL revocation implementation exact-head CI passed all five required jobs on commit `3b54a42f0938e28a9928a8ad598c98b2b1144968` (run #50516238299); experimental GNS was skipped.
- TLS context rotation is implemented in `OpenSslMtlsControlPlane::rotate_contexts` and exposed asynchronously through `ControlPlaneService::rotate_tls_contexts`.
- Context replacement validates the supplied server/client contexts, retains OpenSSL references safely, supports partial rotation (null preserves that direction), and runs on the control-plane I/O owner thread. Existing TLS sessions remain on their original contexts; future handshakes use the replacements.
- The service emits `TlsContextsRotated` on success and `CommandRejected` on failure. Contexts must be fully configured before publication and should be treated as immutable after publication.
- Relevant implementation/tests: `OpenSslMtlsControlPlane.h/.cpp`, `ControlPlaneService.h/.cpp`, `OpenSslMtlsControlPlaneTests.cpp`, `ControlPlaneServiceTests.cpp`, and `docs/architecture/inter-server-control-plane.md`.
- Manager rotation CI run #50516715174 passed all five required jobs. Service/partial-rotation exact-head run #50516991968 passed all five required jobs. Documentation-head run #50516996026 also passed all five required jobs. Experimental GNS was skipped in these runs.
- No local build was run. No PR was created and no merge was performed.

### Next milestone: controlled session retirement after TLS context rotation

The next task is to design and implement bounded, coordinated reauthentication/retirement of existing peer sessions after a context rotation. It is not implemented yet.

Design constraints:
1. Keep all manager/session mutation on the control-plane I/O owner thread.
2. Avoid duplicate authenticated sessions for one ServerID while a replacement session is being established.
3. For outbound desired peers, coordinate redial with the existing reconnect policy and distinguish planned rotation from transient failure.
4. For inbound peers, provide a bounded graceful-close path and rely on the remote peer's desired-peer reconnect policy; do not assume the inbound side can force the remote to reconnect.
5. Define whether rotation applies immediately or after a grace period, how deadlines are measured, and what happens when replacement authentication fails.
6. Keep existing sessions available during the grace period; after deadline, retire old sessions without exceeding peer/event/command memory limits.
7. Test successful reauthentication, failed replacement, timeout, repeated rotation, peer removal during rotation, and shutdown races.
8. Do not claim atomic fleet-wide certificate rollover, zero-downtime rotation, or forced inbound reauthentication. Those require coordination/protocol support beyond local context swapping.


### Follow-up design review — TLS session retirement

- A review of `OpenSslMtlsControlPlane::close_peer()` and `OpenSslMtlsControlChannel::close()` found that administrative close currently removes the peer immediately and closes the underlying TLS connection; it does not drive `SSL_shutdown()` to completion or guarantee TLS `close_notify`.
- Therefore the planned context-rotation reauthentication milestone must not simply call `close_peer()` and label that operation graceful.
- Updated `docs/architecture/inter-server-control-plane.md` to record the limitation and the required sequence.
- Next implementation should add a bounded non-blocking TLS shutdown state machine in connection/channel/manager: retiring state, bounded per-poll shutdown progress, WANT_READ/WANT_WRITE handling, finite deadline, peer registry cleanup, and explicit queued-frame drain/discard policy.
- Only after that should service-level rotation snapshot exact pre-rotation session IDs and schedule their retirement after a grace period. Replacement sessions must not be retired accidentally. Outbound desired peers can reconnect through the existing retry policy; inbound peers rely on the remote side's retry behavior.
- This is a design/documentation clarification only; no graceful session retirement or reauthentication code has been implemented.


### TLS session retirement primitive — implementation in progress (2026-12-19)

- Added `OpenSslMtlsControlChannel::begin_shutdown()` and `pump_shutdown()`. Beginning retirement explicitly discards queued application frames and pending decoded input; new queue/read/write operations are rejected while the channel is shutting down.
- Added `OpenSslMtlsControlPlane::retire_peer(session)` for authenticated sessions. It marks the peer retiring, drives `SSL_shutdown()` on subsequent owner-thread `poll()` calls, and removes the peer after close_notify completion, shutdown failure, or deadline expiry.
- Added `OpenSslMtlsControlPlaneLimits::shutdown_timeout`, default 5 seconds and hard-capped at 1 minute. Zero and excessive values are rejected by both listener and outbound setup validation.
- Retirement emits `PeerDisconnected` with `ControlPlaneFailureReason::AdministrativeShutdown`; service peer-health classification now exposes `AdministrativeShutdown`. Existing service reconnect handling treats this as retryable for desired outbound peers.
- `close_peer()` remains immediate. Service-level retirement command, rotation grace period, old-session snapshot, and automatic rotation-driven reauthentication are not implemented yet.
- Tests added for invalid zero/excessive shutdown deadlines and unknown session retirement. These are validation tests, not yet an end-to-end TLS close_notify exchange test.
- Architecture documentation records the explicit queued-frame discard policy and shutdown deadline.
- CI for the implementation is queued/in progress; no local build was run. Do not mark this milestone complete until exact branch-head CI passes and an end-to-end shutdown test is added.


### Service-level graceful retirement extension

- Added `ControlPlaneService::retire_peer(ServerID)` and bounded `RetirePeerCommand`. It only accepts a desired outbound peer with an authenticated active session.
- The worker removes that session from heartbeat monitoring before manager retirement, preventing heartbeat queue attempts from bypassing the graceful shutdown path.
- Emits `PeerRetirementStarted` when accepted by the worker and `PeerRetired` after the manager reports `AdministrativeShutdown`. The normal desired-peer reconnect policy schedules the replacement outbound connection.
- Connecting/unauthenticated or unknown desired peers are rejected. Inbound peer retirement and rotation-triggered retirement are not implemented.
- Added service test for invalid/unknown retirement requests. Still no end-to-end TLS peer close_notify test; CI is pending for the current branch head.


- Added `ControlPlanePeerState::Retiring` and worker-owned retiring-session tracking. Thread-safe peer-health snapshots now distinguish a session in TLS shutdown from a fully connected peer; the marker clears on disconnect, explicit peer removal, and worker shutdown.


### Reciprocal TLS close_notify and integration test (2026-12-19)

- Fixed clean peer-initiated TLS shutdown: `OpenSslMtlsConnection::read()` now preserves the SSL object after `SSL_ERROR_ZERO_RETURN`, allowing the channel/manager to send the reciprocal `close_notify`.
- `OpenSslMtlsControlChannel::pump_read()` preserves the connection on a clean TLS close (but still closes on a truncated/partial application frame).
- `OpenSslMtlsControlPlane::poll()` now recognizes clean peer `close_notify`, enters the bounded retiring state, and sends its own close notification on subsequent polls. Raw EOF/errors remain transport failures.
- Added a loopback integration test using the existing real mTLS service/outbound reconnect fixture. It checks retirement start/completion events, visible `Retiring` health, reciprocal close notification at the accepting manager, automatic desired-peer reconnect, and updated reconnect/reauthentication metrics.
- CI for exact current head is pending. No local build was run. The integration test must pass before treating graceful retirement as complete.


- Follow-up hardening: a pending application write can also be the first OpenSSL operation to observe peer `close_notify`. The write path now preserves SSL state on `SSL_ERROR_ZERO_RETURN`, and the manager enters reciprocal shutdown instead of misclassifying it as abrupt transport loss.

### TLS rotation-driven graceful outbound reauthentication (2026-12-19)

- Added ControlPlaneServiceLimits::tls_rotation_grace_period (default 30 seconds; valid range 0–5 minutes).
- When rotate_tls_contexts successfully replaces a client context, the I/O worker snapshots exact authenticated desired outbound (ServerID, SessionId) pairs and schedules those sessions for graceful retirement after the configured grace period.
- At expiry, the worker revalidates the desired session and authenticated session IDs, removes the session from heartbeat monitoring, and calls the existing bounded retire_peer TLS shutdown primitive. The existing reconnect policy then redials using the newly published client context.
- A repeated client-context rotation refreshes the deadline for captured sessions that have not begun retirement. Explicit peer removal, explicit retirement, disconnect and worker shutdown clear pending candidates. The pending map is bounded by the currently active desired outbound peer set.
- Server-context-only rotation does not retire outbound sessions. Inbound sessions are not enumerated or forcibly retired by this service; remote desired-peer services must reconnect them. This is not fleet-wide or zero-downtime rotation.
- Updated architecture docs and service API comments. Added validation coverage for an excessive grace period and extended the real loopback mTLS integration test to verify rotation completion, graceful close_notify, old-session retirement, automatic reconnect and reauthentication metrics.
- Implementation commits: 07abe9d (limits/header), 68ca30e (worker scheduling), 0870336 (API contract), 6a0360f (limits test), 84da149 (architecture docs), c11b444 and 21b5b81 (loopback integration coverage).
- At the time this implementation note was first written, exact-head CI was pending. It was subsequently verified on commit `eaa6d0d4423e84583d9ac4809dd32ca15392285f` by run `50521574463` (five required jobs passed; experimental GNS skipped). No local build was run. No PR or merge was created; master remains untouched.

### TLS rotation orchestration — exact-head verification (2026-12-19)

- The implementation and loopback integration coverage for client-context rotation are present on `feature/mtls-control-plane-service`.
- The current service snapshots exact authenticated desired outbound `(ServerID, SessionId)` pairs, waits for the bounded `tls_rotation_grace_period`, revalidates the exact session, then starts bounded graceful TLS retirement. The existing reconnect policy redials with the replacement client context.
- Repeated client-context rotation refreshes deadlines for sessions not already retiring. Removal, disconnect, explicit retirement and worker shutdown clear pending candidates.
- The registry's one-active-session-per-`ServerID` rule means reauthentication is break-before-make per peer, not make-before-break. Inbound sessions are not retired by local service rotation; the remote desired-peer service must reconnect.
- Exact current branch HEAD `eaa6d0d4423e84583d9ac4809dd32ca15392285f`: GitHub Actions run `50521574463` passed Linux GCC, Linux Clang, Windows MSVC, OpenSSL mTLS and GCC ASAN. Experimental GNS was skipped. No local build was run.
- No PR or merge was created; `master` remains untouched.


### Exact certificate replacement verification — 2026-12-19

- Extended `tests/unit/OpenSslMtlsPeerRegistryTests.cpp` to generate a second peer certificate/key with the same URI SAN / ServerID identity and a distinct serial.
- The integration fixture rotates the accepting server context to enforce a CRL revoking the old client certificate, then rotates the service client context to the replacement certificate. The loopback flow requires the replacement session to authenticate, so a reconnect using the old certificate is rejected.
- Exact tested commit: `3346277cad2231b60f10834e43ad607e00cdd175`; GitHub Actions run `50522282552` completed successfully: Linux GCC, Linux Clang, Windows MSVC, OpenSSL mTLS and GCC ASAN all passed; experimental GNS skipped.
- No local build was run. No PR or merge was created; master remains untouched.

### Inbound TLS session retirement after server-context rotation — implementation in progress

- Added worker-owned `inbound_sessions_`, keyed by exact `SessionId` and populated only for authenticated sessions that are not the current desired outbound session. Its size is naturally bounded by the manager's active peer limit.
- Successful server-context rotation snapshots those exact inbound sessions into `pending_inbound_tls_retirements_`, with the configured bounded grace deadline. At expiry, the worker revalidates the session-to-`ServerID` mapping, removes heartbeat monitoring, and invokes bounded manager `retire_peer()`. Disconnects clear both tracking maps; worker shutdown clears all candidates.
- Repeated server-context rotations refresh the deadline for inbound sessions that have not started retirement. The remote desired-peer service owns reconnect behavior; the inbound service only sends graceful `close_notify`.
- Extended the real loopback mTLS integration test with two services: the inbound service rotates its server context, the remote desired outbound service rotates to a replacement client certificate, both retire the exact old session, and the remote peer authenticates again.
- Exact-head CI is pending for this inbound-rotation implementation. No local build was run. After CI, inspect failures and add overlapping-rotation/disconnect coverage if required.
- No PR or merge was created; master remains untouched.


### Inbound TLS rotation — exact-head verification (2026-12-19)

- The inbound session retirement implementation is complete. On successful server-context replacement, the I/O worker snapshots authenticated inbound `(ServerID, SessionId)` pairs, schedules those exact sessions for retirement after the configured grace period, revalidates the session mapping at expiry, and begins bounded TLS `close_notify` retirement.
- Repeated server-context rotations refresh deadlines for inbound sessions that have not begun retirement. Disconnect and shutdown clear the bounded tracking maps. The remote desired-peer service remains responsible for reconnecting; the local inbound service does not own its retry policy.
- The integration test exercises two real loopback mTLS services, replacement client certificate identity, server-side CRL enforcement, graceful retirement on both sides, and successful reauthentication.
- Exact tested branch HEAD: `a0d305bd1c056f05bd7e3239ed584354029483f9`. GitHub Actions run [50524440334](https://github.com/kawalaz/DWE-4.0/actions/runs/50524440334) completed successfully: Linux GCC, Linux Clang, Windows MSVC, OpenSSL mTLS, and GCC ASAN all passed. Experimental GNS was skipped. No local build was run.
- Current branch remains `feature/mtls-control-plane-service`; `master` remains `99c5bc7713e5ef9aa064345d00d0015f0228f35c`. No open PR was found; no PR or merge was created.
- The architecture document was corrected to describe inbound rotation-driven retirement rather than the superseded earlier limitation.

### Next engineering milestone: authenticated handoff message protocol

- Inspect the existing DWSC framing, DWHT handoff schema, region state transfer manifest/chunk codec, and coordinator API before introducing new wire types.
- Define a versioned control-plane message envelope for handoff begin/manifest, snapshot chunks, final deltas, acknowledgements/rejections, status, and abort. Bind every message to the authenticated TLS peer identity; do not trust a sender ID inside payloads.
- Add bounded decoding, explicit transfer IDs, region/source/target/epoch/sequence validation, idempotent duplicate handling, replay rejection, and per-peer/global transfer quotas. Keep transport delivery ACK distinct from staged/applied/committed state.
- First deliver a codec and deterministic unit tests; then add a host-side dispatcher that drains immutable service events on the serialized world/control-plane thread. Keep socket I/O off that thread and do not claim durable recovery or distributed consensus.


### DWHT over mTLS control-plane adapter (in progress)

- Added `RegionHandoffControlPlaneAdapter` as a header-only bridge from the existing DWHT `RegionHandoffWireCodec` to `ServerControlFrameKind::Handoff`.
- Adapter obtains peer identity only from `IAuthenticatedServerTransport`, normally `ControlPlaneService::authenticated_peer`; it never trusts DWHT's claimed sender to establish identity.
- Outbound send validates local sender and authenticated target, encodes DWHT, wraps it in a Handoff frame, and submits through a host-provided bounded queue callback (normally `ControlPlaneService::queue`). A true result means command admission only, not remote delivery/application.
- Inbound receive accepts only Handoff frames, refreshes the session identity from the live mTLS snapshot, decodes DWHT, and verifies sender/target against authenticated peer/local server.
- Host lifecycle contract: bind on `PeerAuthenticated`, call receive on `FrameReceived`, unbind on `PeerDisconnected` / `PeerRetired`. Calls must be serialized on the host consumer thread.
- Added unit coverage for outbound wrapping, inbound identity validation, forged sender, wrong frame kind, and unbind. CI is pending for the adapter commit.
- Not yet implemented: production host event dispatcher, integration into `RegionHandoffCoordinator`, per-transfer quotas/state machine across peers, ACK/NACK/status/abort workflow, and end-to-end loopback handoff test.
- Next: wait for CI; then add a serialized host-side event dispatcher and bounded per-peer transfer state without moving simulation/world mutation onto the TLS I/O thread.


### Host-side mTLS handoff dispatcher — implementation added (2026-12-19)

- Added `RegionHandoffControlPlaneDispatcher.h` as a serialized consumer for immutable `ControlPlaneServiceEvent` values.
- Lifecycle: binds the adapter on `PeerAuthenticated`; handles only `Handoff` frames on `FrameReceived`; unbinds and clears per-peer transfer state on disconnect, connect failure, removal, and retirement.
- Validates each DWHT message against the live authenticated mTLS session identity before dispatching it to the host callback.
- Bounded transfer admission: global/per-peer active transfer counts, global/per-peer reservation of manifest-declared snapshot bytes, bounded chunk-index tracking, duplicate chunk rejection, chunk-byte accounting, strictly increasing per-transfer message sequence, and final-delta admission only after all declared snapshot chunks/bytes have arrived.
- Transfer reservations expire after a configurable deadline; explicit expiry, Abort, and peer teardown release reserved bytes. The host must call `expire()` from its consumer loop.
- The callback is a boundary only: it must enqueue immutable work to the world/simulation thread. No live world mutation or socket I/O is performed by this dispatcher.
- Added `RegionHandoffControlPlaneDispatcherTests.cpp` and registered it under `DWE_WITH_MTLS`. Coverage includes authenticated bind, manifest admission, aggregate quota rejection, chunk handling, duplicate chunk rejection, final-delta gating, callback delivery, and disconnect cleanup.
- Architecture docs updated. This does not yet invoke `RegionHandoffCoordinator`, generate ACK/NACK, provide durable state/recovery, or guarantee exactly-once processing.
- Changes are on `feature/mtls-control-plane-service`; no PR or merge was created and `main` was not modified. Exact-head CI must be checked before claiming build/test success.
- Next: inspect/fix exact-head CI, then connect dispatcher messages to a bounded host transfer manager and coordinator callbacks, with explicit ACK/NACK/status/abort behavior and a real two-service loopback handoff test.


### Handoff protocol controls — implementation added (2026-12-19)

- CI for dispatcher milestone commit `f43769484620d029d37c21b0772c8387e6624bbc` completed successfully: Linux GCC, Linux Clang, Linux GCC ASAN, Windows MSVC, and OpenSSL mTLS passed; GNS manual/experimental was skipped.
- `RegionHandoffControlPlaneDispatcher` now has authenticated outbound helpers for ACK, NACK, STATUS, and ABORT. Frames are encoded and queued via the mTLS adapter; a successful return means command admission only.
- Inbound ACK/NACK/STATUS are routed to a distinct host control callback, independent of inbound snapshot receiver state. ABORT reaches the active transfer callback and releases its reservation, or routes to the control callback if no inbound transfer exists.
- Per-session/per-transfer control sequence numbers reject replay. Sequence maps have a configurable hard entry cap, and transfer expiry/session teardown clears associated entries.
- Tests cover ACK routing without inbound snapshot state, replay rejection, sequence-map capacity enforcement, and outbound ACK frame wrapping.
- Architecture docs updated. This is still not the complete `RegionHandoffCoordinator` integration: source-side transfer tracking, decoding final replication deltas, target staging/freeze/authority/activation callbacks, and a real two-service mTLS integration test remain.
- Changes remain on `feature/mtls-control-plane-service`; no PR, merge, or master changes.
- Next: verify exact-head CI, then implement the host-owned transfer state machine and connect it to `RegionHandoffCoordinator` only after defining how final replication batches are encoded/decoded and how authority state is shared/fenced across servers.


### Final replication delta codec — implementation added (2026-12-19)

- Added `RegionHandoffReplicationCodec.h` with a versioned, bounded codec for `ReplicationKind::Delta` batches.
- Encodes entity update identity/type/lifecycle/revision, position/velocity and despawn IDs. Rejects malformed headers/trailing bytes, invalid IDs/types/revisions, non-finite state, duplicate IDs and update/despawn collisions.
- Adds helpers to encode/decode the DWHT `FinalDelta` payload, including its 64-bit sequence prefix, so a host can construct a `ReplicationBatch` for `RegionHandoffCoordinator::apply_final_delta`.
- Extended dispatcher unit tests with round-trip, malformed/trailing data, duplicate collision and non-finite state cases.
- Still not wired into the coordinator; no authority or world mutation occurs in the codec. Next: use the codec from a host-owned per-transfer state machine and connect callbacks to the coordinator after defining cross-process authority fencing and target staging contracts.


- Final-delta payload helper now enforces the actual DWHT single-frame budget and rejects oversized encoded batches instead of allowing a later transport encode failure. The raw delta codec can serialize larger bounded batches, but fragmented final-delta delivery is not implemented; snapshot chunking must not be mistaken for delta fragmentation.


### Authority-route recovery CI follow-up (2026-12-19)

- CI exposed a test-fixture isolation issue in `RegionMigrationCoordinatorTests.cpp`: an earlier scenario intentionally left server 1 in `Draining`, while the new recovery scenario attempted to assign it as a fresh region owner. The assignment correctly rejected a non-Online owner; the subsequent recovery assertions then failed as a cascade.
- Restored server 1 to `Online` explicitly before the independent recovery scenario. This changes only test setup; production routing/authority logic is unchanged.
- Fix commit: `c92e6d3230dabad08d872393065b2317d54820b4` on `feature/mtls-control-plane-service`.
- Earlier code commits `57dee406d2a9d534a895771d0b77a76a473793b3` and `2bfe34a46868711a8e7c0fdc9fc1c948d855c639` passed required CI. The recovery test commit `c4dd25c43f41a681d7c5dedb6abdbfce7e5aade1` and documentation HEAD `cd52ad5e6dfde32159ed056333680a2adf90b27c` failed only at `dwe_region_migration_coordinator_tests`; compilation succeeded across Linux GCC/Clang, ASAN, and Windows MSVC. OpenSSL mTLS job passed. Recheck CI for the fixture fix before further feature work.
- `master` remains `99c5bc7713e5ef9aa064345d00d0015f0228f35c`; no PR or merge.


### Offline-owner authority-route reconciliation (2026-12-19)

- `WorldRegionDirectory::reconcile_authority` now accepts an authoritative lease whose owner is registered locally but currently `Offline`. It preserves the exact owner and epoch instead of rejecting recovery or selecting a replacement.
- `lookup()` continues to expose the route as `Unavailable` while the owner is offline; when that same server returns `Online`, the preserved route becomes `Active` without changing its epoch. `RegionMigrationCoordinator::is_authority` remains false while unavailable.
- Unknown/unregistered owners remain rejected. Migration commit eligibility still requires the target to be able to remain owner; this change does not weaken transfer preflight or fencing.
- Added restart-style test with a fresh directory, an offline lease owner, route recovery, unavailable serving state, and reactivation after the owner returns.
- Implementation commits: `0a751df1ff94da3a1ab6824ca2835dbde7eddb18` and `699986c323a0f90f5eb2a31dace0bba728d4f6fc`. CI must pass before this milestone is considered verified.
- No PR or merge; `master` remains untouched.


### Bounded authority lease pagination and startup route reconciliation

- Added `RegionAuthorityPage` / `RegionLeaseRecord` and
  `IRegionAuthorityStore::list_leases_after(after_region, limit)`, using ascending
  RegionID keyset pagination. The hard page-size range is 1..1024; invalid limits return
  no page. The in-memory `RegionAuthority` now uses an ordered map and emits bounded
  pages without materializing the full lease registry.
- Added `RegionMigrationCoordinator::reconcile_page`. Hosts call it repeatedly with
  `next_after` until `has_more` is false. Results report processed/reconciled counts
  and rejected region IDs; a bad/unknown owner does not stall later pages.
- Offline but locally registered owners are retained as authoritative and route as
  Unavailable. Unknown/unregistered owners are reported as rejected and are not added
  to local routing.
- Pagination is keyset-based and bounded, not a cross-page snapshot. Changes during a
  scan may require another pass or a backend change stream. A production authority
  store must implement an indexed keyset query and explicitly document its consistency
  semantics; startup scheduling/readiness and retries remain host responsibilities.
- Added unit coverage for ordering, multiple pages, hard limit validation, offline owner
  preservation, unknown-owner reporting and cursor progress.
- Implementation commits: `7983c7bf7a114861778af725fcc6ff16a8702622`,
  `b23760bced921967b57e16f33e75ced83ae6260a`, and
  `c519fc66b05dcf12de116c13464d350197c11977`. Exact-head CI is pending; no local
  build was run. No PR or merge; `master` remains untouched.


### Region routing startup readiness gate

- Added `RegionRoutingBootstrap.h`: bounded per-advance driving of paginated lease
  reconciliation, with configurable page size, page budget per host update, and bounded
  rejected-region diagnostic samples.
- Startup readiness remains closed while reconciliation is in progress. `Ready` is
  published only after the complete keyset scan succeeds with zero rejected leases.
  Unknown owners, authority read failures and invalid/non-progressing pages fail closed.
- The host can explicitly call `start()` to reset and retry. A completed scan can be
  interleaved with other host work using `advance()`; no single call is allowed to
  process more than the configured page budget.
- Added tests for multi-update readiness, fail-closed unknown owners, bounded rejection
  diagnostics and an empty authority registry.
- Important integration boundary: the host must gate listener/session/region admission
  on `status().ready()`; this class does not directly control server listeners. Ready
  means the local route directory is reconstructed, not that every region owner is
  online or that the paginated scan was a global snapshot.
- Commit sequence: `584c49313cc9ebfd269e45f0bfef2d81ab7f4ed0`,
  `c84b6df28c0ef395c5ace2c13a409ad70d862265`. CI pending; no local build run.

## 2026-12-19 update — region-serving admission gate

The startup routing readiness milestone now has a host-facing helper in `engine/world/include/dwe/world/RegionRoutingAdmissionGate.h`. `RegionRoutingAdmissionGate::can_serve_region(region, local_server, expected_epoch)` fails closed until `RegionRoutingBootstrap::status().ready()`, then requires a known route with `Active` status, matching local owner, and exact ownership epoch. It rejects unknown routes, offline owners, migration-in-progress routes, non-owners, and stale/future epochs.

This is an explicit host integration point, not automatic wiring into the UDP listener, player sessions, or simulation scheduler. The host must call it at every region-serving/admission boundary and independently enforce epoch fencing for every authoritative mutation, including in-flight work. It does not by itself provide global consistency, durable authority, or distributed consensus.

Tests were added to `tests/unit/RegionMigrationCoordinatorTests.cpp` for pre-start/reconciling/ready/failed bootstrap states, owner and epoch mismatch, migration state, and offline owner behavior. CI has not yet run for this new admission-gate change. Branch remains `feature/mtls-control-plane-service`; no PR or merge was created and `master` was not changed.

## 2026-12-19 update — epoch-fenced mutation commit boundary

Extended `RegionRoutingAdmissionGate` with `commit_if_authoritative(region, server, expected_epoch, callback)`. It rechecks bootstrap Ready, Active route, exact local owner/epoch, and the live authority-store lease immediately before invoking a synchronous callback. The callback receives region/server/epoch so the host can pass the expected epoch to its durable mutation backend. `can_serve_region` now also checks the current authority-store lease, not only the process-local route.

Tests cover accepted current-epoch callback, epoch mismatch, migration staging, and authority CAS occurring before local route reconciliation; rejected callbacks are never invoked. Important limitation: this is not automatic world mutation wiring. Hosts must route all authoritative mutations through it, deferred work must revalidate at execution, and persistent multi-process storage must compare the epoch atomically with the write to close cross-process TOCTOU races. CI has not yet run for this extension.


### Region-scoped entity mutation service — implementation added

- Added `RegionEntityMutationService.h` as a concrete host-facing wrapper for entity create, update and destroy.
- Each operation passes through `RegionRoutingAdmissionGate::commit_if_authoritative`, checks region ownership for existing entities, and synchronizes the `EntityRegistry` with the `SpatialHashGrid` used by replication interest queries.
- Added unit coverage for current-owner create/update/destroy, spatial-index movement/removal, wrong-region rejection, non-owner and stale/future epoch rejection, non-finite transforms, migration staging, and an authority transfer that precedes local route reconciliation.
- Registered `dwe_region_entity_mutation_service_tests` in the root CMake test configuration.
- Important boundary: this is an explicit host integration path, not a global lock on the low-level `EntityRegistry` APIs. All authoritative host writes must use this service or an equivalent fenced transaction; calls and related registry/spatial/routing operations must be serialized on the world thread. Persistent multi-process storage must compare the epoch atomically with the durable write. Replication publication is not yet universally gated.
- Implementation commits: `ca5d63e7920c65d0acb4faf91eee8f38ac2f86ee`, `25c86138818ef4fca82893ecd64774e1458d9c2a`, and `b66d6eebc342cb3c4394b0fd9e399b53c45ec9e5`. Exact-head CI is pending; no local build was run.
- No PR or merge was created; `master` remains untouched.


### Epoch-gated region replication publication — implementation added

- Added `ReplicationManager::build_region` to build DWRP batches only from entities in the requested region and the client's spatial interest set.
- Added `RegionReplicationServerBridge.h` with `queue_region_replication_batch`: verifies bootstrap readiness, active local route, owner and exact live lease epoch before building and admitting a complete encoded batch to the bounded `ReplicationOutbox`.
- Manager revisions commit only after the outbox atomically accepts every chunk; rejected queue admission leaves the baseline uncommitted. Wrong owner/epoch and migration-in-progress paths do not build or enqueue.
- Added `RegionReplicationPublicationTests.cpp` for region filtering, successful snapshot queue admission, stale-epoch rejection and migration-stage publication closure. Registered the test in root CMake.
- A separate `ReplicationManager` instance is required per region so revision/despawn state remains region-scoped.
- Boundary: this is sender-side host integration. Direct generic replication APIs can bypass it. DWRP wire messages do not yet carry region/ownership epoch, so receiver/forwarder fencing for packets queued before a transfer remains future work. Calls must be serialized with entity, route and authority changes; this does not create a distributed transaction.
- Commits: `cb26bc54e94395235db96928b2b0f2abcf1c58ee`, `96a4d6c128633f3c2d6121d373f02535ba999437`, `efeb5b07461654897b35680e5029a0b46f1e8be2`, `e9e07141176313d3b47fc086005ed051f88f1d63`, `0bc35f222306da5ac34ce63b10980de435a6763c`, and this documentation update. CI is pending; no local build was run.
- No PR or merge; `master` untouched.

## 2026-12-19 update — epoch-fenced region replication receive integration

- Verified GitHub Actions CI run #932 (`50539910301`) for commit
  `1b66c700b196c9be15c293d11f86d644f3e781c2`: completed with conclusion
  `success`. The test fragmentation fixture now accounts for the 26-byte DWRE
  envelope overhead.
- Added `tests/integration/RegionReplicationTransportTests.cpp`. It starts a real
  loopback UDP server and client, completes the authenticated DWEP handshake, sends
  reliable-ordered `WorldSync` messages carrying DWRE-wrapped DWRP snapshots, and
  consumes them with `RegionReplicationClientReceiver`.
- Integration coverage verifies rejection of a stale epoch and wrong region before
  application, application ACK availability only after a successful snapshot apply,
  authority update clearing the old sequence baseline, rejection of the old epoch
  after the update, and successful initialization from a fresh snapshot at the new
  epoch.
- Registered the integration executable as
  `dwe_region_replication_transport_tests` in root CMake with a 30-second timeout.
- Updated `docs/architecture/world-replication.md` with the receive contract and
  concurrency rule: `accept()` and `update_authority()` must execute on the same
  serialized consumer thread. The epoch must come from a trusted lease/routing source.
- Important limitation: this verifies the real network receive path in an integration
  test and provides a host-facing adapter; it does not automatically hook
  `ClientConnection` or create a production game-host receive loop. The application
  still drains and dispatches messages, applies batches atomically, and updates the
  expected epoch from trusted authority state. No production host currently owns this
  loop in the repository. DWRE is not authentication.
- Commits in this step: `48ddce961e46959bcf5c778e96874cbb0198986b`
  (integration test), `5955e338a514da4a09c76c23657a1df46caf7f8c`
  (CMake registration), and `9d0fb4196b84ccc1761a501d1f7989ab81628d41`
  (architecture documentation). Exact-head CI is not yet verified; no local build
  was run.
- Branch: `feature/mtls-control-plane-service`. No PR or merge was created and
  `master` remains untouched.

## 2026-12-19 update — region replication client dispatcher

- Added `RegionReplicationClientDispatcher.h`, a host-facing adapter that drains
  `ClientConnection::drain_delivered()`, routes `WorldSync` through the region/epoch
  receiver, applies complete batches via the caller's atomic callback, and queues
  application ACK and resync messages on `Control`.
- Non-WorldSync messages are returned in `unhandled_messages` so the dispatcher does
  not silently consume gameplay or other application traffic.
- ACK/resync messages refused by the client send queue remain pending for retry;
  `flush_pending_control()` retries them. Host should call `expire()` regularly.
- Added `tests/integration/RegionReplicationClientDispatcherTests.cpp` for authenticated
  loopback UDP coverage of snapshot application, ACK delivery, initial-delta resync,
  wrong-region rejection and authority epoch reset. Registered it in root CMake as
  `dwe_region_replication_client_dispatcher_tests`.
- Documented dispatch ownership and concurrency in
  `docs/architecture/world-replication.md`: `dispatch()`, `update_authority()` and
  `expire()` must run on one serialized client/world consumer thread. Trusted authority
  state remains the host's responsibility; batches must be applied atomically.
- This adapter does not own the connection, subscribe to leases, or automatically hook
  a production game host. Non-WorldSync messages must still be handled by the host.
- Commits in this step: `f9e33667d75b1606e6fd6fbe4e7fe23e80e9e44d` (dispatcher),
  `41c4734ae832cb91c8b8da094a31230a16f708d7` (integration test),
  `621f09cf8f833969df143269282df2cfdf989913` (CMake),
  `ce53d4f57a46745a5fcadaa78c16fdb6947eacfd` and
  `1b507d0ba18cf206f80c5e205a3b95b108945e3d` (explicit includes), and
  `6de3da7ee8bffbf0ea47370f3d0a67898d60d9f1` (architecture documentation).
- Exact-head CI is pending; no local build was run. Branch remains
  `feature/mtls-control-plane-service`; no PR or merge was created and `master`
  remains untouched.


### Client region authority update milestone

- Added DWLU v1 `RegionAuthorityUpdateCodec` and integrated it into
  `RegionReplicationClientDispatcher`.
- Authority changes travel on reliable-ordered `WorldSync`, not the separate
  `Control` channel, so epoch updates have a defined order relative to snapshots/deltas.
- Dispatcher accepts only the configured region and strictly newer epochs; duplicate
  updates are ignored, stale/malformed/wrong-region updates rejected. Epoch change
  resets receiver assembly/sequence state and pending application ACK/resync.
- Integration test covers update followed by stale old-epoch data and a new-owner
  snapshot on the same ordered channel.
- Host must publish the update only after authoritative lease commit and enqueue it
  before new-owner replication. DWLU is protected by the authenticated client session,
  not a substitute for trusted lease sourcing or durable authority verification.
- CI pending for the DWLU milestone; latest implementation commits are recorded in Git.


### DWLU server publication adapter (ordered outbox milestone)

- CI run #954 for `ac2491e15e655622cba452851c98bf93ea7ae6b8` completed successfully.
- Added `queue_region_authority_update()` to `RegionReplicationServerBridge.h`. It fences the committed epoch through the admission gate, encodes DWLU, and atomically enqueues it into the client's bounded `ReplicationOutbox`.
- The host must enqueue DWLU and the successor's first region snapshot on the same serialized world thread and in the same `ReplicationPriority` lane. The outbox is FIFO within a lane; this guarantees DWLU-before-snapshot for those two packets. Do not mix the direct `send_region_authority_update()` path with deferred outbox publication for the same stream.
- Extended `RegionReplicationPublicationTests.cpp` to verify that after lease commit the new owner can enqueue DWLU, invalidate the old replication baseline, enqueue its initial snapshot, and drain the two packets in the expected order with the committed epoch.
- Updated `docs/architecture/world-replication.md` with the ordering contract and limits.
- Commits: `c8c24ef` (outbox publisher), `c361f0e` (ordering test), `1b8188e` (architecture documentation). Exact-head CI is pending; no local build was run.
- Still missing: production host orchestration/session enumeration, real-network end-to-end migration test combining durable lease commit, DWLU, and successor snapshot, and durable distributed authority backend. No PR or merge; `master` untouched.


### Loopback UDP region authority handoff — verified

- Exact branch head `e68b137da4b4525db5197ce71444b90107ea7d39` passed GitHub Actions run #961 (run ID `50544541148`): Linux GCC, Linux Clang, Linux GCC ASAN, Windows MSVC, and mTLS/OpenSSL jobs all succeeded. The experimental GNS adapter job was skipped.
- Extended `tests/integration/RegionReplicationClientDispatcherTests.cpp` to combine the region admission gate, committed in-process migration 91→92, DWLU epoch 2 publication, successor snapshot enqueue in the same `ReplicationOutbox` priority lane, and actual delivery over the loopback UDP session.
- The integration scenario starts from an applied epoch-1 snapshot, verifies its application ACK, then sends DWLU(epoch 2), an intentionally stale epoch-1 snapshot, and the successor's epoch-2 snapshot on reliable-ordered `WorldSync`. It verifies one authority update applied, one stale envelope rejected, the successor snapshot applied, and the new epoch's sequence baseline restarted at 1.
- The first test commit exposed an incorrect fixture assertion: `SpatialHashGrid::upsert` returns void. The test now verifies the inserted entity with `query(...).size() == 1`. Exact-head CI is green after this correction.
- Architecture documentation was updated with the loopback scenario and its limits. This proves the client-visible UDP handoff ordering/fencing path; it does not prove production host orchestration, durable cross-process lease commit, reconnect/bootstrap recovery, crash recovery, or exactly-once processing. The test authority and migration coordinator remain in-process fixtures.
- Next engineering slice: add explicit fault-path coverage for bounded outbox overflow/atomic batch admission and transport rejection retention, then exercise client disconnect/reconnect with trusted authority bootstrap and fresh snapshot. Inspect existing APIs before extending them; do not assume a disconnected dispatcher can resume its old session. The host must create a new dispatcher for a new authenticated session and restore the expected region/epoch from trusted routing state.
- No PR or merge was created; `master` remains untouched.


### Handoff interruption and missed-DWLU recovery fault tests

- CI run #965 (run ID `50546452113`) passed for commit
  `dfbece85c5a6db280907ca0458e74e2a39e0aebc`, verifying transport rejection after
  DWLU acceptance leaves the successor snapshot queued and retries the exact packet
  after transport recovery.
- Extended the same loopback integration test to cover rejection before the first
  handoff packet: both DWLU and successor snapshot remain queued on the old session;
  retiring that session removes its outbox; a replacement session receives only a
  trusted current-epoch bootstrap snapshot, not the missed DWLU or stale old queue.
- Existing reconnect coverage verifies a new authenticated session and dispatcher,
  fresh snapshot at epoch 2, sequence baseline 1, and application ACK.
- Follow-up test commit: `cb463329c3ea519153319ee52f5d1de7c4c39387`.
  Architecture documentation update: `85fc76f16b8a7ef0765c39e288d0dd53f9981945`.
  Exact-head CI for these latest changes is pending; no local build was run.
- Scope limitation: these are outbox and loopback/in-process fault fixtures, not a
  production host disconnect supervisor or durable world-state bootstrap. The host
  must retire the old session queues and reconstruct the new dispatcher from trusted
  durable lease state. No PR or merge was created; `master` remains untouched.


### Bounded replication outbox admission tests — added, CI pending

- Extended `tests/unit/ReplicationWireTests.cpp` to cover exact byte-capacity
  admission, one-byte overflow with queue state unchanged, overflowing multi-packet
  all-or-nothing rejection, empty batch rejection, empty packet rejection, and
  oversized packet rejection without partial admission.
- Tightened `ReplicationOutbox::enqueue_batch()` to reject an empty batch instead
  of returning success for a no-op.
- Updated `docs/architecture/world-replication.md` with the bounded admission contract
  and its scope limits.
- Implementation commits: `4b16823b725fe9ee4bbd79dac9be05bfcb7a6146`
  (boundary tests) and `a14abfd664ade1abf3b871ceff658f8e874a5135`
  (reject empty batches). Architecture documentation commit: `aaa6bde16d8d0a690aadcb11a32016090b295274`.
- CI for the completed milestone is pending; no local build was run. Branch remains
  `feature/mtls-control-plane-service`; no PR or merge was created and `master`
  remains untouched.


### Replication sequence rollback after outbox rejection — added, CI pending

- Found a sequence-gap edge case: `ReplicationManager::build()` and
  `build_region()` allocate a sequence before the bounded outbox has admitted the
  complete batch. A queue-full rejection delivered no packets but consumed the
  sequence, so the next delta could be rejected by the client's contiguous-sequence
  check and trigger resync.
- Added `discard_uncommitted()`, which only releases the latest uncommitted sequence
  reservation. Generic and region-scoped outbox publishers invoke it when encoding
  fails or the complete packet batch is not admitted. Committed or non-tail sequences
  cannot be rewound.
- Added a unit scenario with a deliberately undersized outbox: a multi-chunk snapshot
  is rejected atomically, queue count/bytes remain zero, and the next build reuses
  the same sequence before successful admission to a sufficiently sized outbox.
- Commits: `c90dd0ace31a5851e3075f52cbfa9aa401fe3c20` (sequence reservation rollback),
  `8dea434909a127b7708832a115e9d8a122ab3af2` (generic publisher),
  `c489eabad862ab461f19c970839b4c58165bc4af` (region publisher),
  `d604b67812ee704589305f71d70c3f7d3735a053` (regression test).
- The contract assumes serialized replication production. It does not solve concurrent
  batch reservation or partial direct-transport chunk delivery. Architecture documentation commit: `e7e3e68061369cdb7061f65172a2c0efe1cd155c`. Exact-head CI is pending;
  no local build was run. No PR or merge; `master` remains untouched.

### Replication sequence rollback — encoding failure regression

- Extended `tests/unit/ReplicationWireTests.cpp` to exercise a queued batch whose entity transform is outside the DWEP quantization range. The codec throws before any packet reaches the outbox; the test verifies the outbox remains empty and the tail sequence reservation is released.
- After correcting the entity transform, the next snapshot reuses the same sequence and is admitted/committed successfully.
- This supplements the existing queue-capacity rollback scenario. It does not change the direct-send partial acceptance contract: packets accepted before a later chunk failure may already be visible, so receiver timeout/resync remains necessary.
- Implementation/test commit: `d071ea518e2c6c45abfdc4274f497bcc2f029868`. Architecture documentation commit: `fb954d2cf9b1404032f352f741f04d4453d3ed59`. Exact-head CI is pending; no local build was run.
- Branch remains `feature/mtls-control-plane-service`; no PR or merge was created and `master` remains untouched.

### Encoding rollback test fixture correction

- CI for the first encoding-failure regression exposed a fixture issue, not a production-code failure: the deliberately out-of-range entity was placed outside the test client's replication view distance, so the batch contained no entity and the codec correctly had nothing invalid to encode.
- Moved the test client's view origin to the entity's location so the invalid transform is actually included in the batch. The follow-up repair moves the entity back into the representable range and retries with the same sequence.
- Fix commit: `cdccc2b8494c68230a37b09e86438600722f8690`. CI is pending; do not treat the regression as verified until the exact branch HEAD passes all platforms.


### Multiple outstanding replication sequence reservations — test added

- Added unit coverage for two outstanding ReplicationManager reservations: a non-tail discard is rejected, tail discard succeeds, the released sequence is reused, and the earlier batch can still commit before the replacement tail batch.
- Added out-of-order completion coverage: committing the newer batch first is allowed, the older completion is rejected, duplicate commits are rejected, and the next delta retains the committed revision baseline.
- Updated docs/architecture/world-replication.md with the precise contract and serialized-producer limitation. Sequence allocation/commit/discard are not thread-safe; this is not an out-of-order delivery protocol.
- Test commit: 9b8184258ed79b16714f845abcb45bb322dba10b. Architecture documentation commit: 18a68ae7619a937db31ad677faa27759ce8c93f4. Exact-head CI is pending; no local build was run.
- Branch remains feature/mtls-control-plane-service; no PR or merge was created and master remains untouched.


### Replication delta retry and baseline lifecycle — tests added

- Added unit coverage for snapshot -> changed-entity delta -> outbox rejection -> same-sequence delta retry -> committed unchanged delta.
- Added despawn lifecycle coverage: entity removal emits one despawn, and the committed removal is not repeated.
- Added force_snapshot coverage: the next build uses the next monotonic sequence and returns a fresh snapshot without resurrecting removed entities.
- Updated docs/architecture/world-replication.md. These remain unit-level guarantees; no claim of remote delivery or concurrent world snapshot atomicity.
- Test commit: 2f50f5b7bd8cfe26a0b8721ed74d7fe8f6522801. Architecture documentation commit: 2ad63f0de05cd979add248d4f5fdde88045d135a. Exact-head CI pending; no local build was run.


### Replication delta retry CI fixture correction

- CI exposed that the lifecycle retry test attempted to configure an outbox with a
  byte capacity of 1, but ReplicationOutbox intentionally rejects capacities below
  the maximum channel packet size. The test now configures the smallest valid
  capacity and fills it with one maximum-sized packet before attempting delta
  admission. This tests queue-full rollback while preserving the pre-existing packet.
- Updated the assertion to verify the rejected delta leaves that existing full queue
  unchanged. No production outbox behavior was changed.
- Fix commits: 6242cd156b806dafc167db4cee8aea6017415d67 and
  496dd5fac273fa3a917728bcae984de75ede67dd. Exact-head CI is pending; no local
  build was run. Branch remains feature/mtls-control-plane-service; master untouched.


### Client replication baseline after same-epoch resynchronization — test added

- Extended `tests/unit/ReplicationClientReceiverTests.cpp` with a recovery path after
  an established receiver detects a sequence gap: a newer replacement snapshot is
  applied, a delayed pre-resync delta is rejected without rolling back the baseline,
  and the next contiguous delta is accepted.
- Documented that a newer snapshot may reset the application baseline within the same
  ownership epoch. The host apply callback must still replace world state atomically.
- Test commit: ee7bb03eb09ce91b0f17658935685a1316100f05. Architecture documentation
  commit: 3720e12afd5244a473b2d1462ea3791211067f86. Exact-head CI pending; no local
  build was run. Branch remains feature/mtls-control-plane-service; master untouched.

## 2026-12-20 update — server-coordinated resync over loopback UDP

- Verified CI run #997 (`50552025230`) for prior HEAD
  `cfc56b82fa2fa93175ea991660536c2f1b9aa3f2`: success.
- Extended `tests/integration/ReplicationTransportTests.cpp` to cover the
  full server-coordinated recovery path over authenticated loopback UDP:
  client Control-channel `ResyncRequest`, server
  `ReplicationSessionCoordinator::handle_message`, replacement snapshot,
  delayed pre-resync delta rejection, replacement-snapshot application ACK,
  and acceptance of the next contiguous delta.
- The stale-delta assertion verifies that the delayed packet is actually received,
  does not invoke the application callback, and does not change the replacement
  snapshot sequence or client world state. The follow-up delta must advance the
  baseline by exactly one.
- Updated `docs/architecture/world-replication.md` with the test scope and limits.
- Commits: `5ccc6594589ae097b3e1e6940ebb77df1ffaadda` (stale delta scenario),
  `4d56974a02329997b335bbdd9f3c2e34738fc070` (contiguous delta),
  `a4f6607b9fb542e5fe5746b3f52be97e8c8a8049` (architecture documentation),
  and `98c302c10782f49bc9c11f933879965b2bd5adcd` (tightened delivery/count assertions).
- Exact-HEAD CI is pending; no local build was run. Branch remains
  `feature/mtls-control-plane-service`; no PR or merge was created and
  `master` remains untouched.
## 2026-12-20 update — epoch-scoped replication ACK/resync controls

- CI #1002 for the first loopback resync follow-up failed to compile because
  the test used the region-dispatcher status enum instead of
  `ReplicationReceiveStatus`. Corrected in `28787d56cd5fb00240cbac9e453d0fb00f28ef74`;
  exact-HEAD CI #1003 was started.
- Inspection found a real handoff ambiguity: DWRA v1 ACK/resync frames carried
  only a sequence. A region-local sequence can restart at one after ownership
  changes, so a delayed old-owner ACK could match a successor's sequence-one
  snapshot if routed to the successor's delivery tracker.
- Added DWRA v2 scoped controls carrying region ID and ownership epoch; v1 remains
  the 14-byte unscoped form for non-region replication. Region receivers stamp
  their current authority scope on ACK/resync controls.
- Added `ReplicationAckTracker::set_scope` and
  `ReplicationSessionCoordinator::set_client_scope`. Scope changes reset the
  application-delivery baseline, require a fresh snapshot, reject mismatched
  region/epoch controls, and reject epoch rollback for the same region.
- Added tests for v2 codec round-trip, old-epoch ACK/resync rejection, successor
  ACK acceptance, scope reset and monotonic authority epochs. Extended the region
  dispatcher UDP integration assertions to check region and epoch on controls.
- Documented the host wiring requirement: set the coordinator scope after client
  registration and before sending the new epoch snapshot. Full production host
  orchestration is still outside this repository milestone.
- Commits include `51d30337` (wire and tracker), `9f6ad042` (receiver scope),
  `ac5034a4` (coordinator API), `aaff7b3f` (tracker tests), `1abb4372`
  (dispatcher integration assertions), `a971d39f` (epoch rollback guard),
  `b31a5bbc` (monotonicity test), and `5dda05ec` (architecture documentation).
- CI for this scoped-control series is pending; no local build was run. Branch
  remains `feature/mtls-control-plane-service`; no PR or merge was created and
  `master` remains untouched.
- Follow-up hardening: `ReplicationSessionCoordinator::set_client_scope` now also
  forces the region manager to build a fresh snapshot and clears pending old-scope
  batches/send timers. Reapplying the identical scope is idempotent. This prevents
  a queued old-epoch batch from being transmitted after the tracker has switched
  epochs. Added `scope_matches` to support the idempotent transition.
- Additional commits: `e49a657a` (scope match query), `0eb8be2d` (coordinator
  transition clears old pending delivery), and `69615dfb` (document transition
  behavior). Exact-HEAD CI is still pending.
## Latest replication handoff validation

- CI for exact branch HEAD `dac615141d58955f03d6373effa937093893a6c5` completed successfully (Actions run #1016).
- Extended `tests/integration/ReplicationTransportTests.cpp` to cover the actual `ReplicationSessionCoordinator::set_client_scope()` transition on one authenticated loopback UDP session: epoch-1 snapshot left unacknowledged, scope advanced to epoch 2, successor snapshot applied, delayed epoch-1 ACK rejected, delta remains gated, epoch-2 ACK accepted, and next contiguous delta applied.
- Added matching architecture documentation. This remains an in-process integration test; production host orchestration still must call `set_client_scope` before successor publication.
- Changes are on `feature/mtls-control-plane-service`; no PR, merge, or master update.
## Retryable host hook for replication handoff

- Added `RegionHandoffCoordinator::AuthorityCommittedFn(region, new_owner, new_epoch)` to rebind interested clients after authority lease commit and before target activation.
- If client scope rebinding fails, the handoff remains authority-committed and the callback can be retried; successful callback is not repeated. Target activation is blocked until the callback succeeds. The host must enumerate clients and call `ReplicationSessionCoordinator::set_client_scope` idempotently.
- Added unit coverage for failed binding, retry with committed owner/epoch, and no duplicate callback after success.
- This remains a host integration seam; no production host executable/client-region registry is present in this repository.

## 2026-12-20 update — handoff callback wired to live replication session fixture

- Extended `tests/integration/ReplicationTransportTests.cpp` so the existing authenticated loopback UDP replication session is rebound through the real `RegionHandoffCoordinator::commit_authority()` callback, rather than calling `ReplicationSessionCoordinator::set_client_scope()` directly for the epoch-2 transition.
- The fixture now performs a staged region snapshot, source freeze, final-delta seal and authority commit. Its callback binds the live client session to epoch 2, deliberately reports a partial failure once, and succeeds on retry through the idempotent same-scope binding path.
- The test verifies target activation is blocked while the callback is incomplete, then activates only after the replication session scope is rebound. It continues with successor snapshot delivery, stale epoch-1 ACK rejection, epoch-2 ACK acceptance and contiguous successor delta application over loopback UDP.
- This joins the coordinator and replication-session APIs in one in-process integration scenario. It still does not provide production client enumeration, a production host executable, durable cross-process authority, or a full world-state activation transaction. No local build was run; exact-HEAD CI is required before treating the test as verified.
- Changes are on `feature/mtls-control-plane-service`; no PR or merge was created and `master` remains untouched.


## 2026-12-20 update — bounded region replication interest registry

- Added `RegionReplicationInterestRegistry`, a bounded host-side index from each active client identity to exactly one region scope and the reverse region-to-clients mapping. This matches the current `ReplicationSessionCoordinator` single-scope API; moving a client requires explicit unbind then bind.
- Added global client and per-region capacity limits, stable numeric enumeration, idempotent same-scope bind, rejection of conflicting binds, explicit disconnect/unbind cleanup, and retryable `rebind_region()` that attempts all clients from a stable snapshot even if one callback fails.
- Added unit coverage for capacity, reverse lookup, deterministic enumeration, partial failure/retry, and explicit reassignment. Registered the test in CMake.
- Updated the authenticated loopback handoff integration fixture to enumerate the interested session through this registry and invoke the real `ReplicationSessionCoordinator::set_client_scope()` callback before target activation.
- This is an in-memory bounded host helper, not a durable/distributed subscription store. The host still owns authenticated session lifecycle, serialized mutation, reconnect restoration, and production wiring. No local build was run; exact-HEAD CI is pending.
- Changes remain on `feature/mtls-control-plane-service`; no PR or merge was created and `master` remains untouched.


## 2026-12-20 update — stable player-region assignment contract

- Added `PlayerRegionAssignmentStore.h`, keyed by authenticated `dwe::network::PlayerId` rather than ephemeral `ClientID`/`SessionId`. It provides idempotent assignment, compare-and-move, compare-and-unassign, reverse lookup and bounded keyset pagination by region.
- Added a bounded deterministic in-memory reference implementation and unit tests for reconnect-stable identity lookup, conflicts, capacity, sorted pagination, compare-and-move, unassign and reverse-index consistency.
- Reconnect design: load the player's region assignment by stable PlayerId, then resolve current owner/epoch from `IRegionAuthorityStore`; never persist or trust a cached server owner/epoch in this assignment mapping. A production backend must transactionally maintain both player and region indexes.
- Important limitation: the in-memory implementation is not durable and no production SQL/shared backend is included. This commit establishes the backend contract and deterministic reference behavior only; durable restart recovery still requires a real backend implementation.
- No local build was run. Exact-head GitHub Actions CI is required. Branch remains `feature/mtls-control-plane-service`; no PR or merge; `master` untouched.


## 2026-12-20 update — fail-closed player reconnect resolution

- Added `PlayerReconnectResolver.h`: for an authenticated stable PlayerId it requires completed routing bootstrap, resolves the stored region assignment, reads the current directory route/owner/epoch, and returns a typed reconnect plan.
- Distinguishes local authority, remote authority, migration in progress, offline/unavailable owner, missing route/assignment, invalid identity and local admission denial. Remote plans expose the current owner/epoch; offline owners and migrating regions are not treated as usable targets.
- Resolver is read-only. Host remains responsible for creating the new authenticated session, binding its fresh ephemeral ClientID in the interest registry, setting the replication scope to the returned region/epoch, and sending a fresh snapshot only for a local-authority plan.
- Added unit tests for bootstrap gating, local/remote routing, offline owner, migration, invalid/anonymous identity and missing assignment. Registered in CMake.
- This is not a production reconnect dispatcher and does not add a durable backend. No local build was run; exact-HEAD CI required. Branch remains `feature/mtls-control-plane-service`; no PR/merge and `master` untouched.


## 2026-12-20 update — authenticated player reconnect loopback integration

- Extended `tests/integration/ReplicationTransportTests.cpp` to cover a full reconnect
  on the authenticated loopback UDP path. The fixture now uses short-lived single-use
  TokenAuthenticator credentials for the same stable PlayerId across two transport
  sessions (separate token IDs).
- The test retires the old transport session, removes its ReplicationSessionCoordinator
  delivery/ACK state and RegionReplicationInterestRegistry binding, resolves the stable
  PlayerId through InMemoryPlayerRegionAssignmentStore and the current routing bootstrap,
  then creates a fresh SessionId and ClientID, binds the current region/ownership epoch,
  and requires a fresh snapshot plus its own application ACK before deltas resume.
- Added negative assertions: an old-session application ACK is rejected by the server
  coordinator, an old-session WorldSync packet is rejected by the new receiver, and the
  retired ClientID has no remaining interest binding.
- Architecture documentation updated in `docs/architecture/world-replication.md`.
- Commits: `9e884b8e` (initial reconnect integration), `3830bf06` (architecture docs),
  `d9af34cb` (fix test API usage), `b2ef0af6` (authenticate stable PlayerId in fixture).
- Exact-HEAD CI is pending; no local build was run. The fixture is in-process and uses
  the bounded in-memory assignment store; it does not prove durable restart recovery,
  production disconnect supervision, cross-process authority consistency, or automatic
  remote-owner forwarding. Branch remains `feature/mtls-control-plane-service`; no PR,
  merge, or master update.


## 2026-12-20 reconnect integration CI correction

- Workflow #1061 for `27563ea9` failed at compile time in the integration test on Linux GCC/Clang, Linux OpenSSL mTLS, and Windows MSVC. The common root cause was missing declaration includes in `tests/integration/ReplicationTransportTests.cpp` for the assignment store, routing bootstrap/admission gate, and reconnect resolver.
- Added `#include "dwe/world/PlayerReconnectResolver.h"`, which transitively provides the required assignment store and routing types. Commit: `5eb75589f673b4776a8a872c889d4c210f84ff60`.
- Exact-HEAD CI for this correction has not yet been observed. Do not treat reconnect integration as passing until the new workflow is green.


## 2026-12-20 reconnect scoped-ACK CI correction

- CI #1062/#1063 compiled successfully but failed the same loopback assertion on Linux GCC, Linux Clang, Linux ASan, and Windows: the reconnected session's application ACK did not release its snapshot gate.
- Root cause: `ReplicationSessionCoordinator::set_client_scope()` correctly requires DWRA v2 ACKs carrying the active region and ownership epoch, while the generic `ReplicationClientReceiver` emits an unscoped sequence-only ACK. The reconnect fixture had sent that unscoped ACK after binding epoch 2.
- Updated the host-side integration fixture to stamp the trusted `PlayerReconnectPlan` region/epoch onto the receiver's ACK before encoding it. This preserves the fail-closed server behavior; no production ACK validation was weakened.
- Updated `docs/architecture/world-replication.md` with the host requirement. Fix commit: `521442442a2ab68d8b7ad239f4b0fe5df82834ce`; architecture documentation commit: `1b4c81b0e4c1f220ed7561efb1ec6f5158e4df3e`.
- Exact-HEAD CI must pass before continuing feature work. No local build was run; no PR/merge and `master` remains untouched.


## 2026-12-20 authenticated remote-owner reconnect protocol

- Exact HEAD `24b9b98282aa8e45504c284fb2c40e125fec6369` passed CI workflow #1063 on Linux GCC, Linux Clang, Linux ASan, Windows MSVC and mTLS/OpenSSL before starting this milestone.
- Added `PlayerReconnectControlPlaneAdapter.h`: fixed-size DWRC v1 messages (Request, Accepted, Rejected, Retry) carry request ID, stable PlayerId, assigned RegionID, authenticated requester/target ServerIDs and ownership epoch. Reason codes are bounded.
- Added `ServerControlFrameKind::Reconnect` and live mTLS identity checks in the adapter. Outbound messages must identify the local server as requester and the authenticated peer as target; inbound messages must identify the authenticated peer as requester and the local server as target. Session mismatches and stale identities fail closed.
- Added `PlayerReconnectControlPlaneTests.cpp` for codec round-trip, malformed/truncated frames, identity/routing forgery, stale session identity, and outer server-control frame integration. Registered the test in CMake.
- This is a transport protocol and authenticated adapter only. It does not yet implement receiver-side PlayerId re-authentication/assignment and lease revalidation, request deduplication/expiry, a world-thread reconnect dispatcher, or gameplay session proxy/redirect. Control queue admission is not remote acceptance.
- Commits: `39cad9cd` (protocol/adapter), `f2c6dc5c` (frame kind), `9c39bbc8` (tests), `f584b53a` (CMake), `3d3e12c9` (outer frame test), `ad203f2e` (architecture docs). Exact-HEAD CI is pending; no local build was run. Branch remains `feature/mtls-control-plane-service`; no PR/merge and `master` untouched.


- Follow-up test-source correction: the new reconnect control-plane test's diagnostic newline literals were normalized to ordinary C++ `'\n'` / `"\n"` escapes in commit `f1ab0ba3840100b7390894c00d43a8dfe1f6ccfb`. CI for this exact test correction is queued; no local build was run.


---

## 2026-12-20 — Remote-owner player reconnect dispatcher

### Verified preceding milestone
- Branch: `feature/mtls-control-plane-service`.
- Preceding HEAD: `251199b6f55aabf545d6e3b1edaa9321b0a6e5f8`.
- Exact-head GitHub Actions CI run `50561545976` completed with conclusion `success`.
- This is the verified CI result for the preceding reconnect wire-protocol milestone, not for the dispatcher changes below.

### New receiver-side dispatcher implementation
- Added `engine/world/include/dwe/world/PlayerReconnectControlPlaneDispatcher.h`.
- Added `tests/unit/PlayerReconnectControlPlaneDispatcherTests.cpp`.
- Registered `dwe_player_reconnect_control_plane_dispatcher_tests` under `DWE_WITH_MTLS` in root `CMakeLists.txt`.
- Updated `PlayerReconnectControlPlaneAdapter` so Request frames flow requester -> owner and Accepted/Rejected/Retry responses flow owner -> requester while retaining the original requester/target tuple. Both send and receive validate the direction against the live authenticated mTLS peer identity.
- Dispatcher behavior:
  - consumes immutable `ControlPlaneServiceEvent` records on the serialized consumer thread;
  - binds only exact authenticated `PeerAuthenticated` session/server pairs and enforces a peer cap;
  - accepts only authenticated DWRC Request messages addressed to the local server;
  - resolves the stable PlayerId through `PlayerReconnectResolver` and requires the local server to be the active owner with exact region and ownership epoch match;
  - rejects stale route/epoch, invalid assignment, replay and unbound sessions; returns Retry for transient route or queue pressure;
  - bounds dedup entries and TTL; replay keys are requester ServerID + request ID and survive transport-session replacement;
  - leaves a queue-full request ID retryable;
  - exposes `respond()` so the host can send Accepted only after actual world-thread session admission.
- Critical threading/security contract:
  - enqueue callback admission is not session acceptance; it must enqueue immutable work for the world thread.
  - The world-thread handler must re-run the resolver immediately before admission and validate the player's authentication/authorization assertion through the host's trust mechanism.
  - mTLS authenticates the requesting server, not the end player's credentials.
  - No gameplay proxy, automatic redirect, durable shared assignment backend, or exactly-once session creation is implemented.
- Documentation updated in `docs/architecture/world-replication.md`.
- CI for the new dispatcher HEAD has not yet been verified. Re-check the exact branch HEAD and matching push workflow run; do not infer success from the previous run.
- No local build was run. No PR or merge was created; `master` remains untouched.


### Dispatcher hardening follow-up — 2026-12-20
- Reconnect adapter receive-side checks now validate response direction as well as request direction: requests must be peer -> local; responses must retain local requester -> authenticated peer target.
- `respond()` is restricted to the exact session/requester and player/region/epoch tuple that the dispatcher previously admitted to its bounded queue. A caller cannot fabricate an Accepted response for an unknown request.
- Added regression coverage for reverse-direction response receipt and rejection of a response for a request that was never admitted.
- Latest source/test commit: `48ff9014f031dff593ffc52f37dab43d2d5a012e`; a subsequent documentation-only context update is also on this branch. Re-check the live branch tip and its exact-head CI before claiming verification.
- CI for source/test commit `48ff9014f031dff593ffc52f37dab43d2d5a012e`, run `50562391157`, was queued at last check — https://github.com/kawalaz/DWE-4.0/actions/runs/50562391157. No pass/fail conclusion yet.
- No local build was run. Do not treat this dispatcher milestone as verified until CI for the live branch tip completes successfully.


### Request lifetime and final queue contract — 2026-12-20
- The dispatcher enqueue callback now receives an absolute `steady_clock` deadline derived from the configured deduplication TTL. The host world-thread queue must discard work after that deadline and re-resolve ownership/epoch immediately before admission.
- `LocalAdmissionDenied` is treated as transient and receives Retry rather than being mislabeled as a remote-owner redirect.
- Relevant source/test commits: `e7b5d1f0519329ee58f17c4e0b9808c79309eb98` and `4dd092bc0e5c82f0548cc9468582d3487f178725`; architecture documentation updated in `4e25ed895ada1cdb15f734ad41ca06935bc9e833`.
- A tool-call mistake briefly created a commit on `master`; the master ref was immediately restored with a force-with-lease to its exact prior SHA `99c5bc7713e5ef9aa064345d00d0015f0228f35c`. A live branch read confirmed that exact master SHA. No dispatcher source remains on master.
- Re-check the live feature branch tip and its exact-head CI. CI for the new dispatcher is still pending; no local build was run.


---

## 2026-12-20 — World-thread player reconnect admission

- Added `engine/world/include/dwe/world/PlayerReconnectWorldThreadAdmission.h`.
- The handler runs on the serialized world/simulation thread and re-resolves PlayerId -> region -> current owner/epoch rather than trusting the plan captured by the control-plane consumer. It enforces the request deadline and calls `RegionRoutingAdmissionGate::commit_if_authoritative` immediately before provisioning.
- A required host `ProvisionFn` independently validates delegated end-player authorization and provides a fresh authenticated gameplay SessionId, unique ClientID, position and view distance. The server-to-server mTLS control SessionId is explicitly never used as a gameplay session.
- Successful admission registers the gameplay client with `ReplicationSessionCoordinator`, sets region/epoch scope before publication, binds `RegionReplicationInterestRegistry`, and sends a fresh snapshot. Partial transport acceptance retains the coordinator's exact pending batch for `flush_pending()`; deltas remain gated until application ACK. Zero-chunk snapshot preparation failure rolls back registration and the provisioned gameplay session.
- The handler tracks active stable PlayerIds, rejects duplicate admission, bounds active entries, and provides a world-thread disconnect cleanup path that removes interest and replication ACK/session state.
- Extended `tests/integration/ReplicationTransportTests.cpp` to exercise expiry, stale epoch, delegated PlayerId mismatch, successful admission, duplicate-active rejection, fresh snapshot/ACK and cleanup over authenticated UDP loopback.
- Updated `docs/architecture/world-replication.md`.
- Important boundary: this is local-owner admission orchestration, not a complete cross-server reconnect. DWRC v1 currently carries PlayerId but no signed end-player credential or gameplay transport handoff. Production remote-owner reconnect still requires a trusted delegated identity assertion and real gameplay-session redirect/proxy path. Durable multi-process admission must atomically fence writes by ownership epoch.
- Commits: `263d4dd7a64efaad95ed2972ad8a7f7886f15a8f` (handler), `ba0b2ae539b49d6cadd5545d2de7264d9f9d6630` (loopback integration), `a22f8fa7da8a6556ea0458695ab7ba5306496cf8` and `cafde6732af4a3dfdeccee99fb7f00c114e835ef` (hardening), `5a7ba2d1fbbef378c6f0ab214d7cb8fda3ffaa67` (expiry/duplicate tests), `3a8da1f89138f2f93d321a794d7c3a861c547db7` (architecture docs).
- CI for the live branch tip must be checked before this milestone is called verified. No local build was run. No PR or merge was created; `master` remains untouched.


### World-thread admission hardening and CI correction
- CI for intermediate integration commit `ba0b2ae539b49d6cadd5545d2de7264d9f9d6630` exposed a missing direct include: `PlayerReconnectControlMessage` was not visible from the new world-thread admission header. Added the explicit `PlayerReconnectControlPlaneAdapter.h` include in `a22f8fa7da8a6556ea0458695ab7ba5306496cf8`. The intermediate failure is not the final branch result.
- Added a second resolver + lease check after the host provision callback and before registering replication state. This narrows the window in which a slow identity/session provisioner could leave an old owner admitting a player after authority moved.
- Specified that a provisioner returning Unauthorized/Unavailable must leave no gameplay session or admission side effects behind.
- Additional hardening commits: `3166dd5ecb99546dc96e95939836dfe739f1243a`, `86b566e654bf67d1e4e5221e15e212988ba726ca`, `84493465d8931d1768fff2806f43acb320f3d633`.
- CI for the live branch tip remains pending; re-check the exact HEAD workflow before calling this milestone verified.


## 2026-12-20 — Delegated player reconnect credential boundary

- Previous exact branch HEAD `16f6e7909dad4dc664c5b147f69f3990d675f3bc` passed CI run #1107 (`50563858847`): Linux GCC, Clang, GCC ASan, Windows MSVC and mTLS/OpenSSL all succeeded; optional manual GNS adapter was skipped.
- Added `engine/world/include/dwe/world/PlayerReconnectCredential.h`. It defines a domain-separated canonical signing payload binding issuer, key ID, stable PlayerId, target audience, region, request ID, ownership epoch, issue time and expiry. Verification enforces exact request binding, expiry, maximum lifetime and bounded clock skew before delegating signature verification.
- Signature verification is intentionally injected through `IPlayerReconnectCredentialVerifier`. Production host integration must use a vetted Ed25519 implementation and a trusted issuer/key registry with rotation and revocation. No HMAC/shared signing secret is distributed among gameplay servers.
- Added `tests/unit/PlayerReconnectCredentialTests.cpp` and registered `dwe_player_reconnect_credential_tests` in CMake. Tests use a fake verifier and cover claim binding, malformed key IDs, expiry, clock skew, lifetime and signature rejection. They do not prove real cryptographic verification.
- Updated `docs/architecture/world-replication.md` with the credential boundary and its limitations.
- Important: the credential is not yet transported in DWRC v1 and is not yet enforced by the dispatcher or world-thread admission. Next step is a versioned DWRC protocol extension with strict frame-size bounds, then verifier enforcement before enqueue/admission and two-server integration coverage. Existing DWRC v1 must not silently accept unsigned reconnects as production traffic.
- No local build was run. CI for the new exact branch tip must be checked before calling this addition verified. No PR or merge was created; `master` was not changed.
- Credential hardening: the signed claims also bind the authenticated requesting ServerID, preventing a valid assertion from being replayed by a different authenticated server. The canonical payload includes this field.

## 2026-12-20 — DWRC v2 signed reconnect envelope

- Added `engine/world/include/dwe/world/PlayerReconnectControlPlaneV2.h`: explicit DWRC v2 request-only envelope carrying key ID, nine signed claims and a 64-byte signature. Existing DWRC v1 codec remains unchanged.
- V2 enforces exact frame length, default 512-byte maximum (configurable but never above channel payload maximum), key-ID policy bounds, reserved bytes, required IDs, request-only semantics and equality of all request routing/epoch fields with signed claims.
- Added `tests/unit/PlayerReconnectControlPlaneV2Tests.cpp` and registered `dwe_player_reconnect_control_plane_v2_tests` in CMake. Tests cover round trip, version rejection, malformed key IDs, truncation, configured size bounds and claim mismatch. They do not perform cryptographic signature verification.
- V2 is currently a codec boundary only. Dispatcher/admission still use the DWRC v1 path and do not yet enforce credentials. Do not enable unsigned v1 reconnects in production; next step is mandatory V2 verification in the dispatcher with explicit fail-closed handling and no downgrade.
- CI #1122 passed on previous HEAD `0df865ed95bf607dd6d86b26ebf4527cbc157df0`; no local build was run for this new V2 change. No PR/merge; master remains untouched.


## 2026-12-20 — Signed DWRC v2 enforced by reconnect dispatcher

- Supersedes the earlier codec-boundary-only status above: PlayerReconnectControlPlaneDispatcher now decodes DWRC v2 envelopes only. Unsigned DWRC v1 requests are rejected on the dispatcher admission path with no downgrade.
- Dispatcher constructor now requires an injected IPlayerReconnectCredentialVerifier and Unix-time clock. It validates the credential's exact request claims, validity window, issuer/key/signature through the trusted verifier, and binds claims.requester plus the message requester to the live authenticated mTLS peer identity.
- The bounded enqueue callback now receives SignedPlayerReconnectCredential by value together with the request, resolver plan and deduplication deadline. Host code must retain it in immutable queued work and verify it again immediately before world-thread admission; that second verification is not implemented yet.
- Dispatcher tests now cover successful signed-v2 admission/credential forwarding, invalid signature rejection before enqueue, unsigned-v1 downgrade rejection, and existing owner/epoch/replay/capacity cases. The fake verifier is deterministic test-only logic, not production cryptography.
- Updated docs/architecture/world-replication.md to document the mandatory v2 receive path.
- CI #1131 passed for exact prior HEAD fc7d165a9a7fbcb8f1534c09a3a0142ace4e3b2d (Windows MSVC, GCC, GCC ASan, Clang, mTLS/OpenSSL; GNS skipped). The current dispatcher integration commits have not yet been built by CI. No local build was run. No PR/merge; master remains untouched.
- Next: revalidate the carried credential and expiry on the world thread, then add a dedicated v2 outbound adapter/origin path and two-server integration tests. Production Ed25519 verifier/key registry and gameplay redirect remain host responsibilities.


## 2026-12-20 — World-thread reconnect credential revalidation

- Updated `PlayerReconnectWorldThreadAdmission` to require a `SignedPlayerReconnectCredential`, an injected `IPlayerReconnectCredentialVerifier` and an injected Unix-time clock. The previous unsigned `admit(request, deadline)` entry point has been removed; admission fails closed when the verifier/clock dependencies are not configured.
- The world thread revalidates exact signed claims, issue/expiry policy, issuer/key status and signature before authority admission, then verifies again after the gameplay-session provisioner returns and before replication/interest registration. This catches expiration while queued or during provisioning and catches key revocation between checks; a provisioned binding is retired on failure.
- Added explicit `CredentialRejected` admission status; expired credentials map to `Expired`.
- The existing `tests/integration/ReplicationTransportTests.cpp` reconnect flow now injects a deterministic test verifier and signed credentials for each request. It covers invalid signature, revoked issuer key, expiry while queued, expiry during provisioning (including retirement/no replication registration), stale ownership epoch, delegated gameplay identity mismatch, successful admission and duplicate active-player rejection. These are integration tests using a fake verifier, not production cryptography. No local build was run. CI must validate the latest exact HEAD.
- Production Ed25519 verification, bounded trusted key registry/revocation, durable shared authority and gameplay redirect/proxy remain host/integration responsibilities. No PR or merge; `master` remains untouched.


## 2026-12-20 — Signed world-thread admission integration coverage

- Fixed the compile regression caused by removing the old unsigned two-argument `admit()` API: the reconnect integration test now supplies signed credentials and the required verifier/clock dependencies.
- Expanded reconnect integration coverage for invalid signature, revoked issuer key, credential expiry while queued, and credential expiry during gameplay provisioning. The latter asserts no replication or interest registration remains after the provisioned binding is retired.
- CI for the prior API-only commits failed because `ReplicationTransportTests.cpp` still called the removed unsigned API. The failure was a compile-time call-site mismatch, not a credential verifier/runtime failure. The integration test call sites are now updated; CI for the latest commits is running and must be checked against the exact branch HEAD.
- No local build was run. Production Ed25519 verification/key registry, bounded revocation lookup, two-server v2 outbound flow, durable shared authority and gameplay redirect/proxy remain outstanding. No PR or merge; `master` remains untouched.


## 2026-12-20 — Signed DWRC v2 origin adapter and two-server protocol test

- Added `IPlayerReconnectCredentialSigner` as a host-provided signing seam; the adapter never owns private key material.
- Added `PlayerReconnectControlPlaneV2Adapter`: it requires a live authenticated peer matching the target, validates request and credential policy/time bounds, constructs exact delegated claims, signs them, encodes DWRC v2 and queues only a valid frame.
- Added unit coverage for valid send, wrong target, wrong message kind, invalid clock, timestamp overflow, excessive lifetime, signer failure and changed peer identity.
- CI #1151 passed for exact HEAD `2cf45d282d00c6e0751b5ac3f13930872987b4ca` (GCC, Clang, GCC ASan, Windows MSVC, mTLS/OpenSSL; GNS skipped).
- Next milestone adds a two-server protocol integration fixture connecting the origin adapter to a distinct target dispatcher. Test doubles are not production Ed25519 or real mTLS. No local build was run. No PR/merge; `master` remains untouched.


## 2026-12-20 — Decoupled reconnect dispatcher events from OpenSSL

- CI #1156 failed on Windows MSVC because the new two-server reconnect integration test included `PlayerReconnectControlPlaneDispatcher.h`, which included the full `ControlPlaneService.h` and transitively required `openssl/ssl.h`. The standard Windows job intentionally does not configure/install OpenSSL.
- Added `ControlPlaneServiceEvents.h` to hold transport-neutral control-plane event types and the shared failure-reason enum. `ControlPlaneService.h` and `OpenSslMtlsControlPlane.h` now consume that shared definition; the reconnect dispatcher includes only the transport-neutral event header. This keeps the protocol dispatcher/test independent of OpenSSL while preserving the mTLS service API.
- CI for exact HEAD `f55b2f932b0de6585e9c9f828af73835a1e0be8c` is currently running as workflow #1160 (run ID `50615227665`); check all required jobs before declaring this fixed. No local build was run.
- The two-server fixture still ends at verified dispatcher enqueue and response routing. Next milestone: pass the queued immutable request/credential into `PlayerReconnectWorldThreadAdmission::admit()` in the same fixture, assert a fresh gameplay session is registered, and prove the mTLS peer session is never used as a gameplay session. Existing `ReplicationTransportTests.cpp` already contains useful admission setup patterns. Real process-to-process mTLS and production Ed25519 key management remain outstanding. No PR/merge; `master` remains untouched.


## 2026-12-20 — Two-server reconnect reaches world-thread gameplay admission

- Extended `tests/integration/PlayerReconnectTwoServerTests.cpp` beyond signed DWRC v2 origin -> authenticated target dispatcher -> bounded queue. The queued request and exact signed credential are now passed into `PlayerReconnectWorldThreadAdmission::admit()` on the target server fixture.
- The fixture starts a separate UDP gameplay server and authenticates a fresh gameplay client for the stable PlayerId. A fake delegated credential verifier remains test-only. The provision callback checks the independently authenticated gameplay identity and binds a fresh gameplay SessionId/ClientID.
- Assertions require successful world-thread admission, replication registration, region-interest registration, and explicitly prove that the mTLS control-plane session ID (88) is not used as the gameplay session. The test also retires the admitted binding and closes the gameplay client.
- This is still a single-process integration fixture with two logical control-plane server identities and one real loopback gameplay transport; it is not process-to-process mTLS and does not validate production Ed25519 or key distribution. CI for the first implementation commit #1163 is running; the cleanup follow-up is the current HEAD and needs its own exact-HEAD CI result. No local build was run. No PR/merge; `master` remains untouched.


## 2026-12-20 — Temporarily gate separate-process mTLS test
- Added CMake option `DWE_ENABLE_EXPERIMENTAL_MTLS_SEPARATE_PROCESS_TESTS`, default `OFF`. The process-to-process mTLS test executable and CTest registration are now opt-in and no longer run in the default `DWE_WITH_MTLS=ON` CI configuration.
- The test source remains in `tests/integration/OpenSslMtlsSeparateProcessTests.cpp`; it was not deleted or weakened. Re-enable explicitly with `-DDWE_ENABLE_EXPERIMENTAL_MTLS_SEPARATE_PROCESS_TESTS=ON` after its process lifecycle and Windows support are fixed.
- This is a containment step, not a fix of the test. Next: add bounded child-process wait/termination/reaping and reliable temporary-file cleanup, then implement a real Windows process launcher and restore CI coverage.
- No local build was run. Verify CI against the exact new branch HEAD before treating the CMake change as validated. No PR/merge; `master` remains untouched.


### mTLS separate-process test hardening follow-up — 2026-12-20
- Added bounded child-process supervision on POSIX: nonblocking wait with a deadline, EINTR handling, SIGTERM grace period, SIGKILL fallback and child reaping. The parent now reports a timeout as a test failure instead of hanging indefinitely.
- Replaced the Windows success-only skip with a CreateProcessW launcher, correctly quoted command-line arguments, bounded process wait and forced termination on timeout. This path remains opt-in and still needs an actual Windows+OpenSSL CI execution before it is considered verified.
- Current source commit: `c08f5f3d37a00fa14e6934ca6166389f78eae90c`. The CMake opt-in gate remains OFF by default; source is preserved.
- CI for current HEAD: workflow run `50620080757` is `queued` at last check. Do not claim a pass until that exact-head run completes. No local build was run. No PR/merge; `master` remains untouched.


### Dedicated mTLS process-test CI coverage — 2026-12-20
- The experimental separate-process test remains OFF in ordinary builds, but the dedicated OpenSSL mTLS CI jobs now explicitly enable it.
- Linux mTLS CI configures with `DWE_ENABLE_EXPERIMENTAL_MTLS_SEPARATE_PROCESS_TESTS=ON`, so POSIX process timeout/reaping and real process-to-process TLS are exercised.
- Added a Windows OpenSSL mTLS job using vcpkg; it explicitly enables the test to compile and exercise the new `CreateProcessW` launcher rather than silently reporting a skip.
- Workflow change commit: `4a2e4ef7607fa929c4a7319af0bfaec5c193e9bb`. Exact-head CI is queued/running and must be inspected before treating either platform as verified. No local build was run. No PR/merge; `master` remains untouched.


## 2026-12-20 — OpenSSL Ed25519 reconnect credential implementation

- Added `OpenSslPlayerReconnectCredentialSigner`: loads one issuer's Ed25519 private key from PEM into an opaque RAII-owned EVP_PKEY, binds the signer to its configured ServerID and key_id, and signs the existing canonical domain-separated credential bytes using one-shot OpenSSL EVP Ed25519 (no digest).
- Added bounded, thread-safe `OpenSslPlayerReconnectCredentialKeyring`, indexed by the exact (issuer ServerID, key_id) pair. It accepts only explicitly provisioned 32-byte public keys, rejects duplicate IDs and capacity overflow, enforces not-before/not-after, supports irreversible revocation and fails closed for unknown, expired or revoked keys. No credential can introduce a key.
- Added real-key tests generating ephemeral Ed25519 keypairs at runtime. Coverage includes valid signature, wrong issuer, unknown key, altered signature, tampered claims, key validity, duplicate registration, rotation overlap, revocation, capacity and concurrent verification. No private test key is committed.
- Implemented in the optional `dwe_mtls` target; builds without OpenSSL remain unaffected. The production integration still needs deployment-owned secure private-key provisioning, authenticated distribution of public-key registry updates and operational rotation policy.
- CI for the exact resulting branch HEAD must pass before this milestone is considered verified. No local build was run. No PR or merge; `master` remains untouched.


### OpenSSL reconnect v2 wire integration coverage — 2026-12-20
- Added an OpenSSL-only integration test that drives the actual `PlayerReconnectControlPlaneV2Adapter` with an ephemeral Ed25519 issuer key, captures its emitted DWRC v2 frame, decodes it on the receiver side and validates the credential through the receiver's issuer-scoped public keyring.
- The same test mutates the signature, claimed issuer and player claim to prove signature integrity, issuer scoping and wire/request consistency at the serialized boundary.
- The test is registered only under `DWE_WITH_MTLS` and links the optional `dwe_mtls` target. No production private key or test key material is stored in the repository.
- This closes the gap between isolated signer/keyring unit tests and the v2 adapter/wire codec. The full dispatcher/world-thread two-server path still uses host-provided interfaces and needs a dedicated real-crypto end-to-end fixture before production rollout.


## OpenSSL two-server reconnect end-to-end integration
- Added `tests/integration/OpenSslPlayerReconnectTwoServerTests.cpp`, reusing the existing two-server gameplay admission fixture but replacing deterministic test signer/verifier doubles with an ephemeral real Ed25519 keypair, the OpenSSL PEM signer, and the receiver's issuer-scoped public keyring.
- The integration now exercises origin-side signing, authenticated control-peer binding, v2 frame transport/decode, dispatcher signature verification and queue admission, then world-thread re-verification and authority-guarded gameplay admission with a distinct authenticated gameplay session.
- It verifies modified signatures are rejected before dispatcher queueing and that revoking the issuer key prevents a subsequent signed request from entering the queue.
- The target is registered only under `DWE_WITH_MTLS` and links `dwe_mtls`; existing non-OpenSSL builds remain unchanged. The fixture still uses the established loopback gameplay transport and host provisioning callback, so it does not claim to implement production key distribution or the host's real account/session service.


### OpenSSL two-server reconnect revocation-race coverage — 2026-12-20
- Extended the real-Ed25519 two-server integration test to queue a valid DWRC v2 request at the target dispatcher, then revoke the issuer key from the gameplay provision callback after the world's initial credential check but before its post-provision re-verification.
- The post-provision world-thread re-verification must return `CredentialRejected`, retire the provisioned gameplay binding, and leave replication, region-interest and active-player registries empty.
- A subsequent request signed by the now-revoked key is also rejected by the dispatcher before it can enter the queue. This explicitly tests revocation between the dispatcher and world-thread trust boundaries, not only revocation before dispatch.
- The DWRC v2 codec places the 64-byte signature at the end of the frame; the existing `payload.back() ^= 0x01` mutation therefore changes a signature byte and exercises real signature rejection.
- Exact-head CI is required before this coverage is considered verified. No local build was run. No PR or merge; `master` remains untouched.


### Reconnect dispatcher cross-thread state synchronization — 2026-12-20
- Added a dispatcher state mutex covering peer bindings, replay-deduplication records, expiry, response validation, and public counters.
- consume, respond, and explicit expire now serialize access to shared state. This closes the data race between control-plane event consumption and world-thread response handling.
- Dispatcher callbacks must not synchronously re-enter the dispatcher; enqueue remains limited to immutable work handoff and world-thread admission still re-resolves authority.
- Added a concurrent unit stress case that races duplicate request consumption against world-thread response validation. The test transport callback is separately synchronized in the fixture.
- Exact-head CI is required; no local build was run. No PR or merge; master remains untouched.


### Multi-requester reconnect dispatch isolation — 2026-12-20
- Extended the dispatcher test fixture with a second authenticated requester server and a separate player assignment.
- The same `request_id` from a different authenticated requester is independently admitted, while replay protection remains scoped to `(authenticated requester, request_id)`.
- Dispatcher state is protected by its internal mutex, including the atomic replay-check/enqueue/record sequence. A concurrent burst test launches eight workers with 64 identical requests each and asserts exactly one queue admission and 511 replay rejections.
- Capacity coverage uses a two-entry deduplication limit: the third unique request receives `CapacityRejected`, existing replay keys remain protected, and capacity is reclaimed only after the configured TTL expires.
- Exact-head CI is required; no local build was run. No PR or merge; `master` remains untouched.


### Reconnect request-ID collision coverage — 2026-12-20
- Extended `PlayerReconnectControlPlaneDispatcherTests` with a second valid player assignment and a correctly signed request that reuses an already queued requester's `request_id` while changing the player claim.
- The dispatcher must classify this as replay and leave the original queue entry unchanged. This verifies that idempotency is keyed by authenticated requester plus request ID, not by mutable request claims or the ephemeral transport session.
- Existing coverage also verifies replay rejection after reconnecting the same authenticated server on a new transport session, bounded deduplication expiry, and retry after transient queue pressure.
- Exact-head CI is required; no local build was run. No PR or merge; `master` remains untouched.


### Reconnect dispatcher authenticated-peer capacity lifecycle — 2026-12-20
- Extended the bounded dispatcher unit test to distinguish peer capacity from pending-request deduplication capacity.
- With `max_peers=1`, a second independently authenticated server session is rejected while the first is bound. A disconnect releases the slot, after which the second authenticated peer can bind successfully.
- This verifies deterministic capacity recovery through the peer lifecycle; it does not claim stress coverage for concurrent transport identity-source mutation.
- Exact-head CI is required; no local build was run. No PR or merge; `master` remains untouched.


### Reconnect dispatcher enqueue callback reservation — 2026-12-20
- Changed frame consumption to use a unique_lock and reserve the replay key under state_mutex_ before releasing the lock for the host-provided enqueue callback.
- Added bounded in-flight reservations. Duplicate requests are rejected while the original enqueue callback is running, and in-flight reservations count against max_pending_requests; successful callbacks atomically become remembered replay entries, while failed/throwing callbacks roll back only their own reservation.
- Added deterministic concurrency coverage: pause the first enqueue callback, prove a duplicate is rejected, admit a second unique request only within the remaining capacity, reject a third request while one slot is in flight, and prove callback re-entry into read-only dispatcher counters does not deadlock.
- This change removes the dispatcher mutex from the potentially slow enqueue callback only. Resolver/verifier and outbound send callbacks still execute under the dispatcher lock and remain follow-up work; enqueue exceptions are rolled back and rethrown.
- Exact-head CI is required; no local build was run. No PR or merge; master remains untouched.


### Reconnect dispatcher outbound callback lock boundary — 2026-12-20
- Changed rejection response sends to release state_mutex_ while invoking the adapter transport queue callback, then reacquire it before returning to the serialized receive path.
- Changed world-thread respond() to validate the peer binding and remembered request under the mutex, construct an immutable response snapshot, then send after releasing the mutex.
- The adapter still rechecks the currently authenticated live peer immediately before queueing. This reduces lock contention and allows transport callbacks to safely inspect dispatcher counters; it does not make callbacks re-entrant into arbitrary dispatcher mutations a supported contract.
- Unit coverage now has the outbound queue callback call bound_peers() and remembered_requests() for both rejection and accepted response paths, proving those callbacks are not invoked under state_mutex_.
- Resolver and credential verifier callbacks remain under the receive lock; they require a separate reservation/validation design before being moved.
- Exact-head CI required; no local build run. No PR or merge; master untouched.

### Reconnect dispatcher outbound callback compile correction — 2026-12-20
- Corrected all seven rejection call sites to pass the decoded request snapshot required by the updated reject(lock, session, request, ...) signature.
- The first CI run for 4e2ef60 exposed this as a compile-time error across GCC, Clang, MSVC, and both OpenSSL mTLS builds; this was one shared source error, not independent platform failures.
- Exact-head CI is required for this correction; no local build was run. No PR or merge; master remains untouched.

### Reconnect dispatcher credential-verifier lock boundary — 2026-12-20
- Moved the injected Unix clock callback and delegated-credential verifier callback outside dispatcher state_mutex_. A bounded in-flight reservation is acquired first, preserving replay protection and pending-request capacity during verification.
- Each reservation records its owning transport session and deadline. Peer unbind removes outstanding reservations for that session; after verification the receive path reacquires the mutex and confirms the same reservation and authenticated peer binding still exist before continuing.
- Verification failures and exceptions roll back only the matching reservation. Resolver evaluation remains serialized under the dispatcher lock because its routing/assignment dependencies require host-side serialized access; resolver exceptions also roll back. Enqueue remains outside the lock.
- Added deterministic unit coverage for verifier callback re-entry, duplicate rejection during paused verification, disconnect during verification, and safe rebinding; the stale result must not reach the enqueue queue.
- Exact-head CI is required; no local build was run. No PR or merge; master remains untouched.


### Reconnect dispatcher in-flight TTL expiry — 2026-12-20
- Extended dispatcher expiry to remove in-flight reconnect reservations whose deduplication deadline has elapsed, not only completed replay records.
- A verifier callback that returns after its reservation was expired must fail the existing reservation revalidation and cannot proceed to routing resolution or enqueue. Expiring a request does not unbind its authenticated peer.
- Added a deterministic paused-verifier test that advances expiry while verification is blocked, then confirms the stale verification result is rejected.
- The expiry return count continues to report removed remembered replay records; in-flight reservation cleanup is intentionally not included in that count.
- Resolver execution now runs outside dispatcher state lock under a dedicated resolver mutex. This serializes dispatcher-originated resolver calls; the host must still serialize all other operations on shared routing stores according to their owner-thread contract. No local build was run; exact-head CI is required. No PR/merge; master remains untouched.


### Reconnect resolver callback isolation — 2026-12-20
- Added `IPlayerReconnectResolver` so dispatcher resolver behavior can be independently exercised without coupling tests to concrete routing stores.
- `PlayerReconnectControlPlaneDispatcher` now runs `resolve()` outside `state_mutex_`, under a dedicated resolver mutex that serializes concurrent resolver calls originating from this dispatcher. This keeps the routing resolver serialized while allowing disconnect, expiry, duplicate checks, and read-only dispatcher queries to proceed.
- After resolver completion, dispatcher revalidates the in-flight reservation, owning session, deadline, and peer binding before interpreting the plan or enqueueing work. Disconnect/expiry therefore invalidates stale resolver results.
- Added a paused/re-entrant resolver test: read-only counters are queried during resolution, duplicate request is rejected, disconnect succeeds, and the stale result cannot enqueue.
- The resolver mutex does not replace the host's requirement to serialize all external operations on shared routing stores; host-side migration/bootstrap/assignment operations must continue to obey their documented owner-thread synchronization contract.
- No local build was run. Exact-head CI is required; no PR/merge and master remains untouched.


### Reconnect resolver expiry and exception recovery coverage — 2026-12-20
- Added deterministic coverage for expiry while the resolver callback is paused. The callback result is discarded after its in-flight reservation is expired, and the authenticated peer remains bound.
- Added resolver-exception coverage: the exception propagates, only the matching reservation is rolled back, and the same request ID can be retried successfully after the resolver recovers.
- These tests complement disconnect-during-resolve and duplicate-during-resolve coverage. Exact-head CI is required; no local build was run. No PR/merge; master remains untouched.


### Reconnect response versus peer-retirement ordering — 2026-12-20
- Added a dedicated peer-lifecycle gate shared by accepted/rejected response sends and peer disconnect/removal events.
- The lock order is always lifecycle gate before dispatcher state mutex. A response validates and snapshots under the state mutex, releases state while sending, but retains the lifecycle gate until the transport callback returns. Peer retirement acquires the same gate before touching dispatcher state, so it cannot overtake a response already committed for transmission.
- The send callback may still perform read-only dispatcher queries because state_mutex_ is released during the callback. Callbacks must not synchronously dispatch lifecycle mutations.
- Added deterministic concurrency coverage with a paused response send and concurrent disconnect. Exact-head CI is required; no local build was run. No PR/merge; master remains untouched.


### Reconnect rejection response lifecycle validation — 2026-12-20
- Extended peer-lifecycle ordering to rejection responses generated for replay and admission failures.
- A rejection releases state_mutex_ before acquiring the lifecycle gate, preserving the global lock order; it then revalidates the session binding before sending. If disconnect wins first, the stale rejection is suppressed.
- Added regression coverage proving an already retired session cannot trigger a replay rejection send. The send callback remains outside state_mutex_. Exact-head CI is required; no local build was run. No PR/merge; master remains untouched.
### Reconnect rejection-send lifecycle race coverage — 2026-12-20
- Replaced the stale-session-only rejection lifecycle check with a paused-send race: a replay request enters the outbound rejection callback, then a concurrent peer disconnect attempts retirement.
- The test verifies that disconnect cannot complete while the rejection send is in progress, that the rejection returns `DuplicateRejected`, and that retirement commits after the callback is released. It then verifies that the retired session cannot emit a later rejection.
- This directly exercises the `reject()` lifecycle gate, complementing the existing paused accepted-response race. Production dispatcher behavior is unchanged.
- Exact-head CI is required; no local build was run. No PR/merge; `master` remains untouched.
### Graceful peer retirement handling — 2026-12-20
- `ControlPlaneService` emits `PeerRetirementStarted` as soon as an authenticated TLS session enters graceful retirement, before final transport closure. The reconnect dispatcher previously ignored this event and could continue accepting reconnect traffic during the grace period.
- The dispatcher now serializes `PeerAuthenticated` with lifecycle mutations and treats `PeerRetirementStarted` as an immediate unbind, clearing in-flight reservations for that session. Later `PeerRetired`/disconnect notifications remain safe and idempotent.
- Added a regression test proving that a retiring session is immediately rejected for reconnect work and a replacement authenticated session can bind independently.
- No local build run; exact-head CI required. No PR/merge; `master` remains untouched.


### TLS context rotation retirement event propagation (2026-12-20)
- `ControlPlaneService` now emits `PeerRetirementStarted` when a session scheduled by TLS context rotation reaches its grace-period deadline and `retire_peer()` accepts the retirement.
- This applies to both authenticated outbound desired peers and authenticated inbound peers. The event carries the exact session and server identity and is inserted into the existing bounded service event queue.
- The reconnect dispatcher therefore unbinds the old session at retirement initiation, rather than waiting for the asynchronous TLS close / `PeerRetired` event.
- The queue-capacity reservation already accounts for up to three events per peer during a poll cycle; the new lifecycle events use that reserved capacity and mark the worker failed if its invariant is violated.
- CI must validate this change on the exact branch HEAD. A live authenticated-peer rotation regression test remains a follow-up if the existing test harness can expose the service's inbound/outbound TLS lifecycle without introducing fragile timing.


### Authenticated outbound TLS rotation integration regression (2026-12-20)
- Extended the separate-process OpenSSL mTLS integration test to run the requesting process through `ControlPlaneService`, rather than calling the manager directly.
- The client now proves a real mTLS-authenticated peer and encrypted request/response exchange, rotates its client TLS context, waits through a short configured grace period, and requires `PeerRetirementStarted` to identify the exact authenticated session and expected remote `ServerID{10}`.
- The target remains a separate OS process, so the regression exercises the real socket/TLS handshake and service worker/event-queue boundary.
- The test validates retirement initiation propagation; reconnect-after-rotation and inbound/server-context rotation remain separate follow-up coverage.


### TLS rotation reconnect integration regression (2026-12-20)
- Expanded the separate-process OpenSSL mTLS test to keep the target listener alive across the first authenticated peer's graceful retirement.
- The service-side client now verifies that rotation emits the exact old-session `PeerRetirementStarted`, the old session is retired, and the desired peer automatically reconnects as a distinct authenticated session.
- The replacement session must successfully exchange a second application status frame with the separate server process. The server requires two authenticated sessions, two ping frames, and clean disconnect of both sessions.
- This covers outbound client-context rotation and automatic reauthentication. Inbound server-context rotation remains separate coverage.


### TLS rotation lifecycle ordering assertion (2026-12-20)
- Tightened the separate-process authenticated mTLS rotation regression: it now requires the exact old-session `PeerRetirementStarted` event to be observed before the replacement session's `PeerAuthenticated` event.
- The event-order assertion is deliberately scoped to the service event stream; it does not infer that the lower-level transport registry is synchronously cleared before the TLS close completes.
- The test still requires the replacement session to be distinct and to complete an application-frame exchange. This remains outbound/client-context rotation coverage; inbound/server-context rotation is not claimed.
- No local build or test was run. Exact-head CI is required; no PR/merge and `master` remains untouched.


### Inbound/server TLS context rotation integration coverage (2026-12-20)
- Converted the separate-process mTLS test server to run under `ControlPlaneService` while retaining its real loopback listener and OpenSSL peer registry.
- After the first authenticated client sends an application ping, the server queues a replacement server TLS context. The service must report rotation completion for one authenticated inbound peer and publish `PeerRetirementStarted` for the exact old session and server identity.
- The client does not rotate its own context in this scenario; it must observe the old connection loss, automatically reauthenticate as a distinct session, and complete a second application-frame exchange.
- This exercises server-context rotation across the service worker/event boundary and a real separate-process client. Exact-head CI is required; no local build/test was run.


## 2026-12-20 — Inbound TLS rotation with multiple independent server peers

- Exact-head CI for commit `6c582d1b0a77f90e548fb609745c328e6a9fe7f6`, workflow run `50659479158`, completed successfully: Linux mTLS/OpenSSL, Windows mTLS/OpenSSL, Linux GCC, Linux Clang, Linux GCC ASAN and Windows MSVC all passed. The manual/experimental GNS job was skipped.
- Extended `OpenSslMtlsSeparateProcessTests.cpp` from one requesting process to two independent requesting server processes with distinct certificate URI SAN identities mapped to distinct `ServerID` values.
- The target process now waits until both original peers are authenticated before triggering server-context rotation. It then verifies both exact original sessions enter graceful retirement, each peer reauthenticates with a distinct replacement session, both peers complete application exchanges before and after rotation, and the registry ends with exactly two authenticated replacement peers.
- This tests multi-peer inbound rotation across actual process boundaries on the Linux and Windows OpenSSL jobs. Exact-head workflow run `50660779924` for commit `b4fbfa1734688ae14fa4170b179942f1345594ef` passed all six required jobs (Linux/Windows mTLS, GCC, GCC ASAN, Clang and MSVC); the manual/experimental GNS job was skipped.
- Follow-up hardening: count retirement lifecycle events per exact old session and application pings per session, requiring exactly one retirement event for each old session and one exchange on each old and replacement session. This prevents a duplicate lifecycle event or one peer doing all the exchanges from being hidden by aggregate counts.
- No local build was run. No PR or merge was created; `master` remains untouched.

### Inbound multi-peer TLS rotation exact-count verification (2026-12-20)
- Exact-head workflow run `50661668786` for commit `d83922d317b2597b24779a530ef866e1229b662a` completed successfully on all six required jobs: Linux mTLS/OpenSSL, Windows mTLS/OpenSSL, Linux GCC, Linux GCC ASAN, Linux Clang, and Windows MSVC. The manual/experimental GNS job was skipped.
- The integration regression now requires exactly one `PeerRetirementStarted` event for each original authenticated session, exactly one application ping on each original and replacement session, exactly four total pings across the two peers and their replacements, and exactly two authenticated replacement peers remaining in the registry.
- This validates inbound/server TLS context rotation with two independent client processes and exact per-session lifecycle/exchange accounting on both Linux and Windows.
- No local build was run. No PR or merge was created; `master` remains untouched.

### Next mTLS integration milestone
- Add separate-process integration coverage for simultaneous client-context rotation across multiple authenticated outbound peers. Keep this distinct from the already verified inbound/server-context rotation scenario so failures identify which side's TLS context lifecycle is affected.
- Require per-peer retirement events, distinct replacement sessions, successful application exchanges before and after rotation, exact peer registry membership, and bounded cleanup on both Linux and Windows.
- Do not broaden to larger peer counts until the two-peer outbound scenario is stable under exact-head CI.

### Concurrent outbound client-context TLS rotation test added (2026-12-20)
- Extended `OpenSslMtlsSeparateProcessTests.cpp` with a second, isolated process scenario: two independently authenticated outbound client services rotate their client TLS contexts concurrently while the target server keeps its server context unchanged.
- Each client must observe exactly one `PeerRetirementStarted` for its original session before a distinct replacement session authenticates, then complete a second application-frame exchange.
- The target server verifies both original sessions disconnect before their replacements authenticate, each of the four original/replacement sessions carries exactly one application ping, and exactly two replacement peers remain authenticated.
- The existing two-client inbound/server-context rotation scenario remains intact and runs first in the same integration executable.
- This implementation is committed on the feature branch; exact-head Linux/Windows mTLS CI is required before treating the new outbound scenario as verified. No local build was run. No PR or merge; `master` remains untouched.

### Separate-process mTLS test timeout (2026-12-20)
- The opt-in separate-process integration executable now runs two independent multi-peer scenarios sequentially: inbound/server-context rotation and concurrent outbound/client-context rotation.
- Increased its CTest timeout from 30 to 180 seconds so the process-level timeout/reaping paths have room to complete across both scenarios on Linux and Windows. The test remains opt-in.
- Exact-head CI is required to validate the expanded test and CMake configuration. No local build was run.

### Concurrent outbound client-context rotation CI verified (2026-12-20)
- Exact-head CI run `50663232587` for commit `78a06509651f5848ba2310472c81797a101a1668` completed successfully on all six required jobs: Linux mTLS/OpenSSL, Windows mTLS/OpenSSL, Linux GCC, Linux GCC ASAN, Linux Clang, and Windows MSVC. The manual/experimental GNS job was skipped.
- The process integration now executes two independent scenarios sequentially: two clients reconnect after inbound/server-context rotation; then two independent outbound client services rotate their client contexts concurrently against an unchanged target server context.
- In the outbound scenario each client verifies exactly one retirement-start event for its original session, a distinct authenticated replacement session, and application traffic before and after rotation. The server verifies both original sessions disconnect before replacement authentication, exact per-session ping counts, and exactly two replacement peers in its registry.
- The CTest timeout was raised to 180 seconds for the combined process scenarios. The executable remains opt-in.
- No local build was run. No PR or merge was created; `master` remains untouched.

### Next outbound TLS rotation coverage gap
- Current outbound scenario runs two separate client service processes, each with one desired outbound peer. It verifies concurrent rotations across processes, but does not yet verify one client service rotating a context while managing multiple desired peers at once.
- Next focused milestone: one outbound service with two distinct desired peer connections, rotate its client TLS context once, and assert one retirement/replacement per peer, exact per-session application exchanges, both desired bindings retained, and bounded cleanup. Keep the existing separate-process scenarios unchanged as regression coverage.


### One outbound ControlPlaneService managing two desired peers (2026-12-20)
- Added a third isolated scenario to `OpenSslMtlsSeparateProcessTests.cpp`: one client process owns one `ControlPlaneService` and registers two desired outbound peers with distinct `ServerID` values (10 and 12), each served by a separate target process with its own server certificate/SPIFFE identity.
- The client uses one shared outbound TLS context, performs one client-context rotation after both original peers have exchanged application frames, and requires exactly one retirement-start event for each original session before either replacement is accepted.
- The client requires distinct replacement sessions for both peers and exactly one application-frame response on each original and replacement session. Each target process independently verifies the old session disconnects, the replacement authenticates, and both application exchanges complete before shutdown. The client also requires the service health snapshot to retain exactly two desired peers and report both as active after reauthentication.
- The earlier inbound multi-client rotation and two-independent-outbound-client rotation scenarios remain in the executable as regression coverage.
- This is implementation coverage only until exact-HEAD Linux/Windows mTLS CI passes. No local build was run. No PR or merge was created; `master` remains untouched.


### Harden exact mTLS rotation event accounting and process cleanup (2026-12-20)
- The one-service/two-outbound-peer integration scenario now requires exactly one matching `TlsContextsRotated` completion event, rather than treating one or more matching events as success.
- The inbound multi-client rotation scenario has the same exact-one completion-event requirement.
- If only one of the two target server processes for the multi-peer scenario starts successfully, the test now explicitly reaps/terminates the started child instead of leaving it running until the outer test timeout.
- The preceding exact-head CI run `50666027757` passed all six required jobs before this hardening change. The new commit requires its own exact-head CI before verification. No local build was run. No PR or merge; `master` remains untouched.

### Fail-fast cleanup for the one-service/two-peer mTLS scenario (2026-12-20)
- The parent integration test now waits for target-server completion only after the multi-peer client exits successfully.
- If the client cannot be spawned, times out, or exits unsuccessfully, both target-server children are promptly reaped through the existing bounded termination helper instead of each consuming a 30-second wait.
- This changes only test failure-path cleanup; the TLS protocol assertions and successful-path timeouts remain unchanged.
- Exact-head CI is required. No local build was run. No PR or merge; master remains untouched.

### Isolated desired-peer reconnect with a surviving mTLS peer (2026-12-20)
- Added a separate-process loopback mTLS scenario with one client ControlPlaneService managing two desired outbound peers.
- After both peers authenticate and complete an application-frame exchange, the client explicitly retires only ServerID 10. The service must emit the exact retirement-start event, close that TLS session, automatically redial the retained desired endpoint, and authenticate a distinct replacement session.
- ServerID 12 is hosted by a stable target process that expects exactly one authenticated session and one application exchange. The client asserts that this peer never disconnects or reauthenticates while ServerID 10 reconnects.
- The client checks that both desired bindings remain registered and active after recovery and that ServerID 10 retry counter resets after successful reauthentication. The ServerID 10 target requires both old and replacement sessions to exchange application frames and disconnect cleanly.
- This is controlled graceful-retirement/reconnect coverage through the real socket/TLS/service-worker path; it is not claimed as an unannounced remote crash or packet-loss test. Exact-head Linux/Windows mTLS CI is required. No local build was run; no PR/merge and master remains untouched.


### Multi-peer reconnect CI failure diagnostics (2026-12-20)
- Exact-head CI for `753d064` compiled the mTLS targets on Linux and Windows, but the separate-process mTLS test failed on both OpenSSL platforms.
- Corrected the stable-target server's expected final registry size: in the no-replacement scenario, the client closes its one stable session during normal shutdown, so the registry must be empty rather than retain one peer. The server loop now waits for that expected empty state instead of timing out.
- Added bounded peer-health details to client connect-failure diagnostics (retry count, disconnect count, connect-failure count, and last failure message) so any remaining reconnect failure identifies the service state.
- This is a test-harness correction/diagnostic change, not a claim that the reconnect regression now passes. Exact-head Linux/Windows mTLS CI is required. No local build was run; no PR/merge and `master` remains untouched.


### Abrupt inbound transport-loss reconnect coverage (2026-12-20)
- Added `ControlPlaneService::abort_inbound_peer(ServerID)`, a worker-serialized operation that force-closes one authenticated inbound session without TLS `close_notify`, clears heartbeat/inbound-retirement tracking, and emits `PeerDisconnected` classified as `TransportClosed`.
- Updated the isolated two-desired-peer integration scenario: the target for client `ServerID 10` now force-closes the first authenticated inbound transport after its application exchange. The client must observe the unexpected disconnect, automatically redial and authenticate a distinct replacement session, and complete a second exchange.
- The independent `ServerID 12` connection remains the control peer and must not disconnect or reauthenticate. This scenario no longer calls `retire_peer()`; it does not mistake graceful retirement for abrupt transport loss.
- This is a deterministic forced socket close at the remote service boundary, not a process crash or packet-loss simulation. Exact-head Linux/Windows mTLS CI is required; no local build was run. No PR/merge; `master` remains untouched.


### Inbound transport-abort API validation (2026-12-20)
- Documented the asynchronous contract of `abort_inbound_peer`: admission returns immediately; successful execution emits `PeerDisconnected` with `TransportClosed`, while an unknown/non-active inbound peer emits `CommandRejected`.
- Added service unit coverage for invalid empty ServerID and worker-side rejection when the requested inbound peer has no authenticated session. The separate-process test continues to cover the successful forced-close/reconnect path.
- Asserted that the worker-side abort rejection increments `command_execution_rejections` exactly once, tying the event-level failure to the public service health snapshot.
- Exact-head CI for the preceding abrupt transport-loss implementation (`202daef`) passed all six required jobs, including Linux/Windows mTLS and GCC/ASAN/Clang/MSVC. This follow-up commit requires a fresh CI run.


### Abrupt transport-loss health assertions (2026-12-20)
- Strengthened the separate-process unexpected inbound transport-loss reconnect scenario: in addition to replacement authentication and stable-peer isolation, it now requires exactly one disconnect for the affected outbound peer, `TransportClosed` as its last failure classification, and nonzero cumulative reconnect/successful-reauthentication counters.
- Failure diagnostics now print the accounting result and cumulative reconnect metrics. This ties the externally observed socket-loss path to the service's published operational health snapshot.
- Fresh exact-HEAD CI is required; no local build was run. No PR/merge; `master` remains untouched.


### Fix mTLS transport-loss test diagnostic variable lifetime (2026-12-20)
- Exact-head CI for `7190239` exposed a compile error on both Linux and Windows: health values were declared inside the reconnect polling loop but referenced by the timeout diagnostic after the loop.
- Moved diagnostic state to the enclosing function scope and update it from each health snapshot. The reconnect completion predicate still evaluates the current snapshot; only timeout reporting uses the retained last-observed values.
- This is a test compile fix; fresh exact-head CI is required. No local build was run. No PR/merge; `master` remains untouched.

### Exact reconnect accounting and surviving-peer health (2026-12-20)
- Tightened the abrupt transport-loss integration regression to require exactly one retry dial and exactly one successful reauthentication, with zero connect failures for the affected desired peer. This prevents an unexpected extra retry/re-authentication from being hidden by nonzero counters.
- The independent surviving peer must remain in the Connected state on its original session, with zero disconnects and zero connect failures; event-stream isolation alone is no longer the only proof that it stayed healthy.
- This is test-only assertion hardening. Exact-head Linux/Windows mTLS CI is required; no local build/test was run. No PR/merge; master remains untouched.


### Fix surviving-peer health diagnostic scope (2026-12-20)
- Exact-head CI for `4658fd2` found that the newly added `stable_peer_health_is_clean` flag was local to the polling loop but also printed after the loop in timeout diagnostics; Linux and Windows mTLS builds failed at that reference.
- Moved the flag to the enclosing client-test scope and update it from each health snapshot, matching the existing retained reconnect counters. The completion predicate continues to evaluate the current loop snapshot, and timeout output reports the last observed value.
- No assertion was weakened. This is a compile-scope correction; exact-head CI must pass before this test hardening is considered verified. No local build/test was run; no PR/merge and master remains untouched.


### Unlimited outbound reconnect counter saturation (2026-12-20)
- Hardened `OutboundPeerReconnectPolicy` unlimited-retry mode (`max_attempts == 0`) against wrapping its public 32-bit retry counter after long-running operation. The counter now saturates at its representable maximum while capped backoff scheduling continues.
- Added deterministic policy coverage proving unlimited mode schedules beyond the default ten-attempt budget without reporting exhaustion.
- This is a bounded-counter correctness hardening; no local build/test was run. Exact-head CI is required. No PR/merge; `master` remains untouched.


### Exercise unlimited retries through due-retry consumption (2026-12-20)
- Strengthened the reconnect-policy regression so the twelve unlimited retries are not merely scheduled repeatedly: each retry is advanced to its due time and consumed exactly once before the next failure is scheduled.
- The assertion now also requires no retry to remain queued after the sequence, while the retry counter reaches twelve and the unlimited policy never reports exhaustion. This models the service's schedule/consume lifecycle more faithfully without changing production behavior.
- No local build/test was run. Exact-head CI is required. No PR/merge; `master` remains untouched.


### Repeated outbound peer transport-loss integration scenario (2026-12-20)
- Added a separate multi-process mTLS scenario in which the target for ServerID 10 aborts two successive authenticated inbound sessions. The outbound client must authenticate three distinct sessions, account for exactly two transport disconnects/reconnect attempts/successful reauthentications, and retire both prior sessions.
- ServerID 12 runs as an independent target and must remain connected on its original session with zero disconnects or connect failures throughout the repeated reconnect sequence.
- The server-side test records each aborted session and validates the expected replacement-session and application-frame lifecycle; the client validates exact health counters and that old sessions are no longer authenticated.
- No local build/test was run. Exact-head Linux/Windows mTLS CI is required before considering this scenario verified. No PR/merge; master remains untouched.

### Repeated reconnect target session accounting correction (2026-12-20)
- CI for commit `53f5157228db0cfd8a3a424a50f1e73e30ecc33a` exposed that the separate-process mTLS test target stored only one replacement session per ServerID.
- The repeated-abort scenario intentionally needs two distinct replacement sessions for peer 10; deduplicating by ServerID kept the observed replacement count at one, causing the target server to wait until its deadline and stop accepting the final reconnect.
- The test now records every distinct replacement session when exercising inbound transport aborts, while retaining the single-replacement-per-peer behavior for TLS context rotation and graceful reconnect scenarios.
- This is a test-harness accounting correction; production reconnect policy and service behavior are unchanged.
- Linux and Windows mTLS separate-process CI must pass on the exact follow-up commit before treating the scenario as verified. No local build/test was run; no PR or merge; `master` remains untouched.

### Repeated reconnect failure diagnostics (2026-12-20)
- The first repeated-session accounting correction was insufficient: Linux and Windows mTLS integration runs still fail in the separate-process reconnect scenario.
- Added failure-only session ID traces on both sides: server-observed ping sessions and aborted sessions, plus client-authenticated, pinged, and disconnected peer 10 sessions.
- These traces are diagnostic only and do not weaken assertions or change production behavior. Use the next exact-head CI output to identify whether the missing transition is client ping dispatch, server frame receipt, or transport retirement.
- No local build/test was run. No PR or merge; `master` remains untouched.

### Repeated reconnect test completion handshake (2026-12-20)
- CI for `04e3aef` showed the repeated reconnect client could satisfy its local completion predicate immediately after queueing the ping on the final peer-10 session. Queue acceptance did not prove the frame had reached the server; the client then stopped and closed the transport, leaving the server with only two observed pings.
- The repeated reconnect client now waits for the pong on the final peer-10 session before stopping. This makes the third session's application exchange observable rather than treating an accepted queue operation as delivery.
- The aborting server scenario now expects the inbound registry to be empty after the client has completed the final exchange and shut down; the earlier expectation of one active registry entry conflicted with the client's intentional shutdown.
- The final CI must confirm three distinct peer-10 sessions, two aborts, and a successful pong on the surviving third session on both Linux and Windows.
- No local build/test was run during this change. No PR or merge; `master` remains untouched.

### Windows repeated reconnect target exit diagnostics (2026-12-20)
- CI for `575a617` passed the full Linux mTLS suite and five of six Windows mTLS tests. The remaining Windows failure is the peer-10 server-process assertion after the repeated reconnect client has already succeeded.
- Windows child processes are created with `CREATE_NO_WINDOW` and do not inherit the parent's stderr, so server-side failure diagnostics are not visible in the workflow log. Added parent-side reporting of each target process's wait result and exit code before the existing assertions.
- This is diagnostic-only; it does not weaken the three-session/two-abort requirements or alter service behavior. The next Windows CI run will distinguish a server assertion exit (e.g. return 19) from a process wait/timeout failure.
- No local build/test was run. No PR or merge; `master` remains untouched.



### Successful handoff quota release (2026-12-21)
- Added an explicit host-driven completion operation to the region handoff control-plane dispatcher. After the host's `RegionHandoffCoordinator` confirms commit/activation, it can release the snapshot's global and per-peer byte reservations immediately rather than waiting for the transfer timeout.
- Completion leaves a bounded per-session/transfer tombstone for one timeout window, rejecting delayed/replayed frames while retaining inbound/outbound control sequence state. Tombstones are capped by the configured control-sequence capacity and cleared on peer teardown or expiry.
- Added unit assertions for immediate quota release, duplicate completion rejection, and delayed final-delta replay rejection. Exact-head CI is required; no local build/test was run. No PR or merge; `master` remains untouched.


### Handoff completion precondition hardening (2026-12-21)
- `complete_transfer` now verifies that every manifest-declared snapshot chunk was received and the exact declared byte count arrived before releasing quota and creating a replay tombstone.
- Added regression coverage for premature completion rejection. The host must still call completion only after `RegionHandoffCoordinator` confirms commit/activation; transport completeness alone does not establish authority commit.
- CI required for this exact commit; no local build/test was run.


### Handoff inactivity deadline enforcement (2026-12-21)
- The dispatcher now enforces an active transfer's deadline when processing later frames and when accepting host completion; periodic `expire()` is no longer the only enforcement point.
- Late frames and completion after timeout are rejected while stale transfer state, quota reservations, and sequence entries are cleaned up. Unit regression coverage exercises both paths.
- CI must validate this exact commit; no local build/test was run. No PR or merge; `master` remains untouched.


### Reject late transfer control messages (2026-12-21)
- The dispatcher checks the active transfer deadline before dispatching any transfer-scoped control frame (ACK/NACK/STATUS/Abort). Previously the control-message branch ran before expiry enforcement, allowing late ACK/NACK/STATUS to reach the host callback.
- Regression coverage verifies a late ACK is rejected without invoking the control callback and that expired transfer quota is released.
- CI validates the exact commit; no local build/test was run.


### Unified inbound sequence protection for handoff frames (2026-12-21)
- The control-plane dispatcher now uses one bounded per-session/transfer inbound sequence cursor for manifest, snapshot chunks, final-delta frames, and ACK/NACK/STATUS/Abort control messages.
- Previously, data frames and control frames advanced separate cursors. A peer could submit a control message at sequence N and then have a data frame with the same or lower sequence accepted, despite both arriving from the same authenticated sender for the same transfer.
- Added a regression that interleaves an ACK with snapshot/final-delta traffic and verifies a repeated sequence is rejected while the next sequence is accepted. Active transfers now consume an entry in the configured bounded sequence table.
- Exact-head CI is required; no local build/test was run. No PR or merge; master remains untouched.


### Expire idle control-only sequence state (2026-12-21)
- The dispatcher now tracks idle deadlines for sequence cursors created by control-only ACK/NACK/STATUS/Abort traffic and successful outbound control sends.
- expire() removes stale inbound/outbound sequence cursors when no active transfer or completed-transfer tombstone owns that key. Active transfer deadlines and completed tombstones remain the source of lifetime for their sequence state.
- Disconnect, active-transfer expiry, abort, and completion cleanup also remove the auxiliary deadline entry.
- Added a regression proving that a control-only ACK replay is rejected during its retention window and a fresh sequence cursor can be admitted after expiry. This prevents a peer from permanently consuming the bounded sequence table with one-off transfer IDs.
- CI for exact commit 55756c3 passed on Linux GCC, Linux GCC ASAN, Linux Clang, Windows MSVC, and mTLS OpenSSL on Linux/Windows. Commit 58d97d0 requires its own CI run; no local build/test was run.
- No PR or merge; master remains untouched.


### Cancel buffered snapshot state when a region handoff aborts (2026-12-21)
- Fixed an abort-path resource/liveness bug: aborting a handoff while its snapshot was still being received previously reset routing and released the source but left the target RegionStateTransferReceiver active with buffered chunks until its transfer timeout.
- Added an explicit receiver cancellation operation and invoke it when the coordinator successfully transitions the migration directory into AbortPendingRelease. Failed source-unfreeze retries remain idempotent and do not delay receiver cleanup.
- Added coordinator regression coverage that starts a snapshot, aborts before staging, verifies buffered bytes are released immediately, and proves a fresh transfer can be started without waiting for timeout.
- No local build/test was run; exact-head CI is required. No PR or merge; master remains untouched.


### Notify host when a control-plane handoff transfer is interrupted (2026-12-21)
- The dispatcher previously released transport reservations on peer disconnect or transfer timeout but gave the host no lifecycle signal. A RegionHandoffCoordinator could therefore remain in Preparing/SnapshotStaged while its transport transfer had already disappeared.
- Added an optional TransferInterruptedFn callback with authenticated session/peer identity, transfer ID, region, source epoch, and a typed reason (peer unavailable or timeout). It is invoked before dispatcher transfer state is discarded; hosts must enqueue immutable cleanup work for the serialized world thread and perform any coordinator abort there.
- Added a timeout regression validating the callback identity and reason. Existing constructors remain source-compatible because the callback is optional and appended after the existing control callback.
- Exact-head CI is required; no local build/test was run. No PR or merge; master remains untouched.


### Verify all handoff interruption lifecycle paths (2026-12-21)
- Added dispatcher regressions for both remaining host-notification paths: periodic `expire()` of an inactive transfer and peer disconnect while a transfer is active.
- The tests assert the callback fires before state is discarded, carries the authenticated session/peer plus transfer/region/epoch identity, and distinguishes `TimedOut` from `PeerUnavailable`. They also verify reservations are released after notification.
- The earlier late-frame timeout test remains in place. Together these cover timeout discovered by incoming traffic, explicit periodic expiry, and peer teardown; they still validate a host callback contract, not a production host-to-world-thread queue integration.
- Exact-head CI is required; no local build/test was run. No PR or merge; `master` remains untouched.


### Fix Windows repeated-reconnect integration-test timeout (2026-12-21)
- The Windows mTLS job exposed a timing mismatch in the separate-process regression: the repeated-reconnect client is allowed 28 seconds to observe two retries, while the inbound test server stopped collecting events after 25 seconds.
- Extended only the repeated-abort server scenario's observation window to 35 seconds. Other server scenarios retain the 25-second bound. This gives the target process time to observe both disconnects and replacements instead of reporting a false lifecycle-accounting failure while the client is still within its own deadline.
- Corrected the Windows parent-process exit diagnostic newline so an exit code of 19 is not concatenated with a multi-character literal's numeric value.
- This is a test-harness timing correction, not a relaxation of the assertions: exact session count, two disconnects, two reconnects, and stable peer isolation remain required.

### World-thread handoff interruption bridge seam (2026-12-21)
- Added `RegionHandoffWorldThreadBridge`, a small adapter that turns the dispatcher's interruption callback into an immutable work item admitted to a host-provided world-thread queue.
- The queue contract is explicit: admission must be thread-safe and asynchronous (never execute inline); the abort handler runs only when the host drains the queue on its serialized world thread. The event preserves session, authenticated peer, transfer ID, region, source epoch, and interruption reason.
- Queue rejection and queue-admission exceptions are contained so they cannot interrupt dispatcher cleanup, and are exposed through a rejection counter. The host must monitor this counter and provide an overload/retry policy; silently dropping cleanup is not safe.
- This is an integration seam, not a claim that the current server runtime has a production world-thread task queue or that coordinator lookup/abort is already wired. The repository currently exposes the coordinator as a host-driven primitive and has no concrete runtime-owned queue/registry to bind safely. The host AbortFn must resolve the coordinator using (session, transfer ID), validate peer/region/epoch, and call abort with the correct idempotent source-unfreeze callback.
- Added unit coverage for deferred execution, identity preservation, queue rejection, and exception containment. Exact-head CI is required; no local build/test was run. No PR/merge; master remains untouched.

### World-thread coordinator registry and retryable interruption abort (2026-12-21)
- Added `RegionHandoffWorldThreadRegistry`, owned exclusively by the serialized world thread. It maps authenticated transport identity `(session, transfer_id)` to the actual `RegionHandoffCoordinator` and idempotent source-unfreeze callback.
- Registration binds and validates peer, region, and source epoch against the coordinator. A mismatched peer or stale identity cannot abort a handoff.
- The bridge handler can call registry.handle() on the world thread. Pre-fence interruptions call the coordinator's real `abort()`; authority-committed/activated handoffs are never rolled back.
- If source release fails, the coordinator remains in `AbortPendingRelease` and the registry retains it. The host's serialized maintenance loop calls `retry_pending_aborts()` until release succeeds. Late duplicate events after cleanup are harmless.
- Added tests for duplicate registration, peer mismatch, deferred execution, actual coordinator abort, retryable unfreeze failure, successful retry, and duplicate late events.
- Host integration must register each transfer when its coordinator begins, construct the bridge with a handler calling registry.handle(), and invoke retry_pending_aborts() from the world-thread maintenance loop. No runtime-wide automatic wiring is claimed.
- Exact-head CI is required; no local build/test was run. No PR/merge; master remains untouched.


### Bidirectional handoff registry identity and coordinator lifetime (2026-12-21)
- Extended registry registration with an explicit authenticated remote endpoint role. The default remains `Source` for inbound transfers where the local coordinator is the target; outbound transfers can identify the remote peer as `Target`. Registration now validates the peer against the selected coordinator endpoint rather than assuming every remote peer is the source.
- Added `unregister_coordinator()` so the serialized world-thread owner can remove every non-owning registry entry before destroying a coordinator. The registry still does not own coordinators; callers must honor this lifecycle contract.
- Added regression coverage for outbound peer identity, rejection of unrelated peers, and removal of coordinator entries before reuse/destruction.
- This improves registry-level bidirectional identity handling but does not yet implement complete bidirectional ACK/NACK/ABORT orchestration or durable transfer recovery. No local build/test was run; exact-head CI is required. No PR/merge; master remains untouched.


### Typed handoff control payload codec (2026-12-21)
- Added typed payload structures and encode/decode helpers for ACK/NACK sequence+reason, STATUS phase+last-sequence, and ABORT reason.
- Host-side control callbacks can now parse protocol payloads without duplicating raw byte offsets or big-endian decoding. Numeric phase/reason codes remain explicitly host-defined and bounded by existing wire validation.
- Added round-trip and malformed/unknown-code regression tests.
- This is protocol parsing support, not a claim that remote control messages automatically drive coordinator callbacks; orchestration remains a host integration responsibility.
- Exact-head CI is required; no local build/test was run. No PR/merge; master remains untouched.


### Stabilize concurrent outbound mTLS rotation test on Windows (2026-12-21)
- The Windows separate-process run showed that both outbound clients completed their TLS-context rotation, but the shared inbound target failed its independent lifecycle assertion at the shorter observation deadline.
- Extended the target's observation window to 35 seconds only for the concurrent outbound-rotation case (the repeated-abort case keeps its existing 35-second window; unrelated scenarios retain 25 seconds). The parent now allows 40 seconds to collect the target's result.
- Added parent-side target completion/exit-code diagnostics so a future failure distinguishes a timeout from a target-side assertion exit. Assertions still require both original and replacement sessions and one application-frame exchange per session; no lifecycle requirement was removed.
- No local build/test was run. Exact-head Linux/Windows mTLS CI is required. No PR/merge; `master` remains untouched.


### Route active-transfer ABORT through the control callback (2026-12-21)
- Fixed a dispatcher routing defect: ABORT received while a transfer was active previously bypassed the control callback, was sent to the generic data callback, and caused transfer state/quota to be discarded without the host's control-plane handler seeing it.
- All ACK/NACK/STATUS/ABORT messages now use the control callback. For an active transfer, the dispatcher first checks region and source epoch against the admitted manifest and enforces the shared inbound message sequence.
- Active ABORT releases transfer reservations and removes transfer state only after the host control callback accepts it. A rejected callback leaves the transfer and quota intact for retry. The accepted ABORT sequence remains as a replay-protection cursor until its normal expiry.
- Added a unit regression test proving active ABORT reaches only the control callback, releases global/per-peer quota after acceptance, and rejects replay.
- No local build/test was run. Exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Queue handoff control messages onto the serialized world thread (2026-12-21)
- Added `RegionHandoffControlMessageWorldThreadBridge`, the control-message counterpart to the existing interruption bridge. It copies the authenticated session/peer identity and complete decoded ACK/NACK/STATUS/ABORT wire message into a host-owned asynchronous world-thread queue.
- Its callback returns true only when the queue accepts the work item, allowing the dispatcher to retain active transfer state and sequence position when the queue is full or throws. The handler executes later when the host drains the queue on the serialized world thread.
- The bridge deliberately does not assign meanings to numeric ACK/NACK reason or STATUS phase codes, and does not directly mutate a coordinator. The host handler must validate transfer registration/endpoint role and implement the chosen protocol semantics; ABORT must remain role-aware and must not roll back authority after the fence.
- Added tests for deferred handling, preservation of complete message identity/payload, queue rejection, and exception containment.
- No local build/test was run. Exact-head CI is required; no PR/merge; `master` remains untouched.


### Validate and route control messages to registered handoff coordinators (2026-12-21)
- Added `RegionHandoffControlMessageRegistry`, owned and called on the serialized world thread. It registers a transfer against the authenticated session, remote endpoint role, local endpoint, coordinator identity, region, and source epoch.
- Before dispatch it checks the queued event peer, wire sender/target, transfer ID, region, epoch, and coordinator lifetime/phase identity. ACK/NACK, STATUS, and ABORT payloads are decoded into typed structures before host callbacks run.
- Host callbacks remain responsible for protocol semantics. In particular, ABORT is not mapped blindly to `coordinator.abort()`: source/target role and authority-fence state must inform the host's decision. No arbitrary meanings are assigned to numeric reason/phase codes.
- Added tests for ACK/NACK/STATUS/ABORT routing, typed payload decoding, peer and epoch mismatch, malformed payload rejection, and coordinator unregister.
- No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.


### Expose authenticated endpoint role to handoff control handlers (2026-12-21)
- The control-message registry already stored whether the authenticated remote peer represented the source or target, but the ACK/NACK/STATUS/ABORT handler signatures did not receive that role. This contradicted the documented requirement that ABORT and other control semantics be role-aware.
- Passed the registered `RegionHandoffRemoteRole` into every host handler. The router still leaves protocol code semantics to the host, but the host can now distinguish inbound-from-source and inbound-from-target messages without inferring role from untrusted wire fields.
- Updated unit handlers to assert the expected source role for all four message kinds. Exact-head CI is required; no local build/test was run. No PR/merge; `master` remains untouched.


### Bound world-thread control registry registrations (2026-12-21)
- Added a configurable maximum entry count to RegionHandoffControlMessageRegistry (default 4096). New registrations are rejected at capacity; duplicate keys remain rejected without consuming capacity.
- Added unregister_transfer(session, transfer_id) so the host can release one completed/aborted transfer registration without unregistering every transfer owned by the same coordinator.
- Added unit coverage for capacity rejection, per-transfer removal, idempotent removal, and capacity reuse. Coordinator-wide unregister remains available for teardown.
- No local build/test was run. Exact-head CI is required; no PR/merge; master remains untouched.

### Enforce per-transfer control-message replay sequence in world-thread registry (2026-12-21)
- The world-thread control registry now tracks the last successfully dispatched wire message sequence per authenticated session/transfer registration.
- Zero, duplicate, and out-of-order message sequences are rejected as `Replay`. The cursor advances only after the selected host callback accepts the message; missing/rejecting handlers do not consume the sequence, so handler retry remains possible.
- Extended unit coverage for callback rejection followed by retry, duplicate ACK replay, and monotonically increasing sequence across NACK/STATUS/ABORT.
- This is an in-memory per-registration replay guard, not durable replay protection across process restart or transfer re-registration. Exact-head CI is required; no local build/test was run. No PR/merge; `master` remains untouched.


### Correct per-transfer unregister placement in handoff registries (2026-12-21)
- Corrected the prior control-registry capacity patch after exact-head CI exposed a class-placement error: the control-message registry was missing `unregister_transfer(session, transfer_id)`, while the interruption registry contained a duplicate declaration.
- Kept exactly one per-transfer unregister method on `RegionHandoffWorldThreadRegistry` and added the intended method to `RegionHandoffControlMessageRegistry`. This preserves independent cleanup of one control route while retaining sibling registrations.
- Existing unit coverage already exercises idempotent removal and capacity reuse; this change aligns the header API with those tests.
- CI for exact commit is required; no local build/test was run. No PR/merge; `master` remains untouched.


### Contain and expose world-thread bridge handler exceptions (2026-12-21)
- Both world-thread bridges now catch exceptions thrown while queued work is executed. A failing host handler can no longer unwind through the queue-drain loop or terminate the world-thread task runner unexpectedly.
- Added a separate `handler_failures()` counter; queue-admission rejection remains independently observable through `rejected_enqueues()`.
- This is deliberately not an automatic retry: queue admission already counts as dispatcher acceptance for control messages, and a throwing handler may have performed partial side effects. Retrying blindly could duplicate mutations. Hosts must monitor handler failures and make handlers idempotent or reconcile the affected transfer using authoritative coordinator state before scheduling recovery.
- Added regression coverage for exceptions in both interruption and control-message handlers, including the distinction between queue rejection and execution failure.
- Exact-head CI is required; no local build/test was run. No PR/merge; `master` remains untouched.


### Stabilize separate-process outbound TLS rotation assertions (2026-12-21)
- CI exposed a lifecycle race in the multi-client outbound-rotation integration scenario: clients correctly exited after receiving their final PONG, closing authenticated sockets before the server process evaluated its final assertions. The server then observed registry size zero even though both replacement sessions had authenticated and exchanged application frames.
- Changed the server-side assertion to track the peak concurrent authenticated registry size during the scenario. It still requires the expected number of simultaneously authenticated replacement sessions, while no longer requiring short-lived client processes to keep sockets open after successful completion.
- Kept per-session PING/PONG counts, original-session disconnect checks, and replacement-session counts as independent assertions. This does not weaken the message-exchange or reconnect checks.
- Exact-head CI is required; no local build/test was run. No PR/merge; `master` remains untouched.


### Surface world-thread handoff handler failures for reconciliation (2026-12-21)
- Extended both world-thread bridges with an optional failure callback invoked on the serialized world thread when the queued abort/control handler throws. The callback receives the original immutable event, including authenticated session/peer and transfer/message identity, so the host can quarantine it and reconcile authoritative coordinator state.
- Added a separate `failure_notification_failures()` counter for exceptions thrown by the host's failure callback. Existing constructors remain source-compatible because the new callback is optional.
- This is not an automatic retry or proof that the handler made no changes. The failure callback must record/quarantine the event; it must not replay it blindly. Control-message dispatcher acceptance still occurs at queue admission, so a later handler failure requires host reconciliation rather than transport-level replay.
- Added regressions verifying both bridge failure callbacks receive the original identity and are counted independently from queue rejection and handler exceptions. Exact-head CI is required; no local build/test was run. No PR/merge; `master` remains untouched.


### Add bounded in-memory quarantine for failed handoff handlers (2026-12-21)
- Added `RegionHandoffFailureQuarantine`, a serialized-world-thread-owned bounded FIFO for failed interruption and control-message events. It retains immutable event identity for later reconciliation and never replays work automatically.
- Duplicate interruption records are keyed by session + transfer ID; control-message records by session + transfer ID + message kind + sequence. Capacity overflow is explicit (`Full` plus a dropped counter); records are never silently evicted. The host inspects the front record and removes it only after reconciliation.
- This queue is in-memory only, not crash-durable. Production hosts needing restart recovery must persist the same event identity and coordinator reconciliation state in their own durable store. All methods are world-thread-only, not internally synchronized.
- Added tests for insertion, deduplication, capacity overflow, explicit removal, and reuse of capacity. Exact-head CI is required; no local build/test was run. No PR/merge; `master` remains untouched.


### Add storage-agnostic append-only handoff journal foundation (2026-12-21)
- Added a versioned fixed-width handoff journal codec with a monotonic record sequence, transfer identity, lifecycle milestone, snapshot/final-delta cursors, and an FNV-1a checksum for accidental corruption (not authentication).
- Added `IRegionHandoffJournalStore`: adapters may report append success only after durable flush; recovery must preserve append order and report corruption. `RegionHandoffJournal` validates sequence continuity and legal phase transitions, and does not advance memory state when durable append fails.
- This is a storage contract and journal validator, not a production durable backend. The repository has no general persistence abstraction or filesystem/database journal adapter. It does not persist snapshot bytes, mutate authority, or replay host callbacks. Host integration must durably stage target world data and reconcile journal state with the authoritative lease store after restart.
- Added tests for milestone recovery, sequence restoration, checksum damage, illegal transitions, and append failure. No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.


### Make journal append failures explicitly recoverable (2026-12-21)
- Replaced the journal store's ambiguous boolean append result with `Durable`, `NotWritten`, and `Indeterminate`. A store may return `NotWritten` only when it guarantees no part of the record was appended; ambiguous write/flush outcomes must return `Indeterminate`.
- An indeterminate append now poisons the in-memory journal instance: later appends are rejected until a complete successful recovery scan establishes the actual durable tail and next sequence. This prevents a retry from reusing a sequence number when the prior record may already exist on disk.
- Added tests for definite non-write, ambiguous append that actually reached the store, blocked duplicate retry, and recovery clearing the blocked state.
- Still no production store adapter or host/coordinator integration. No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.


### Keep handoff journal writes blocked after failed recovery scans (2026-12-21)
- Recovery now enters a blocked state before reading the store and clears it only after the entire append-only history has been read, decoded, sequence-checked, and transition-validated. Read errors, checksum damage, malformed records, gaps, or illegal transitions leave writes blocked.
- This closes a safety hole where a failed recovery on a fresh journal instance could previously return false but still permit a subsequent append at sequence 1 over an unknown or corrupt durable tail.
- Added regression tests for read failure, checksum corruption, blocked appends after failed recovery, and clearing the block only after a successful complete scan.
- Prevented global journal sequence wraparound rather than allowing uint64_t to roll over.
- Still no production store adapter or coordinator integration; this is validation hardening only. No local build/test was run; exact-head CI is required. No PR/merge; master remains untouched.


### Enforce globally unique handoff transfer IDs in journal history (2026-12-21)
- The journal now rejects a transfer ID reused with a different region/source/target/source-epoch identity, both during append and full recovery scans. This prevents a caller from accidentally creating two independent histories under one protocol transfer ID and makes recovery ambiguity explicit.
- Added append-time and crafted-history recovery regression tests.
- This remains journal validation only; coordinator integration and a production durable store adapter are still outstanding. No local build/test was run; exact-head CI is required. No PR/merge; master remains untouched.


### Fix optional client-rebind callback handling in handoff coordinator (2026-12-21)
- The first authority-commit call now records whether a client replication-scope rebind callback is required. If omitted, activation is allowed; if supplied and it fails, the requirement remains pending and cannot be bypassed by retrying without the callback.
- Added a complete handoff regression path covering commit and activation with the optional callback omitted.
- This fixes coordinator state handling only; it does not add durable journal integration or a production journal store adapter. No local build/test was run; exact-head CI is required. No PR/merge; master remains untouched.


### Add explicit source-freeze intent to handoff journal schema (2026-12-21)
- Added the append-only `SourceFreezeIntent` event (numeric value 10) so a host can durably record its intention before freezing source-region mutations.
- Legal transition: `SnapshotStaged -> SourceFreezeIntent -> SourceFrozen`; the previous direct `SnapshotStaged -> SourceFrozen` history remains accepted for compatibility with existing journal records.
- Added a journal test that persists the intent before the completed-freeze milestone.
- This is schema/test groundwork only: `RegionHandoffCoordinator` is not yet wired to the journal, and no production store adapter or restart replay exists. No local build/test was run.


### Correct missing SourceFreezeIntent enum declaration (2026-12-21)
- Exact-SHA CI for `7855f86` found that the event was referenced by validation and tests but had not actually been declared in `RegionHandoffJournalEvent`; the event-range validator also still capped values at 9.
- Added the append-only numeric value 10, extended event validation through 10, and allowed both the legacy direct `SnapshotStaged -> SourceFrozen` transition and the new `SnapshotStaged -> SourceFreezeIntent -> SourceFrozen` transition. Intent can also terminate in Aborted or ReconciliationRequired.
- This is a compile/schema correction only. Coordinator integration and a production durable store remain outstanding. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Durable source-freeze intent integration (2026-12-21)
- Added opt-in journal-enabled `RegionHandoffCoordinator` constructor taking a journal, store adapter, and transfer ID. The existing constructor remains explicitly non-durable.
- Journal mode records `Begun` before directory migration, `SnapshotStaged` after target staging, `SourceFreezeIntent` before the host freeze callback, and `SourceFrozen` after callback success.
- A false freeze callback is retryable only if the host guarantees no source mutation. A thrown callback records `ReconciliationRequired` best-effort and blocks further operations. Journal append failures also block coordinator progress.
- Added a regression test that recovers the journal between freeze intent and completion and verifies the event order.
- This is only the first integration slice: final-delta, authority-commit, activation, and abort milestones remain unwired. No production durable store, snapshot-byte persistence, or restart callback replay exists. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Durable final-delta and authority-commit milestones (2026-12-21)
- Journal-enabled handoffs now persist `FinalDeltaSealed` with the exact final sequence before advancing to the sealed phase.
- `AuthorityCommitIntent` is flushed before the authority fence. `AuthorityCommitted` is appended after the migration coordinator reports the new lease/route commit. A failed/ambiguous migration commit is recorded as `ReconciliationRequired` best-effort and blocks further coordinator operations.
- Target activation is recorded as `Activated` after the host activation callback succeeds. If the journal append fails after a side effect, the coordinator is blocked; host-side reconciliation is required.
- Extended the in-memory regression path through final-delta seal, authority commit, journal recovery, and target activation.
- Journal mode remains opt-in. The host must serialize operations, and callbacks must obey their documented atomic/no-op contracts. This does not provide production persistence, callback replay, or automatic restart recovery. Abort journaling remains a separate follow-up because its side-effect ordering needs an explicit intent protocol. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Persist abort intent before handoff rollback (2026-12-21)
- Added append-only `AbortIntent=11` to the journal schema. Pre-authority lifecycle states may transition to `AbortIntent`, which can terminate only in `Aborted` or `ReconciliationRequired`; the prior direct `Aborted` transitions remain accepted for older journal histories.
- Journal-enabled abort now flushes `AbortIntent` before reverting the directory route, cancelling receiver state, or invoking the host source-release callback. It appends `Aborted` only after release succeeds. A callback exception or an unexpected directory-abort failure records `ReconciliationRequired` best-effort and blocks further operations. A false release result remains retryable under the documented no-op/idempotency contract.
- Preserved retry behavior for the legacy non-journal coordinator when authority commit fails during a definite preflight condition such as an offline target. Journal mode remains conservative because the migration API can report false after an ambiguous authority/route boundary.
- Added recovery assertions for the persisted abort intent and final abort milestone, plus a guard against abort after authority commit. This remains journal validation/in-memory adapter coverage, not production crash recovery; no durable store adapter or callback replay exists. No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.


### Persist target activation intent (2026-12-21)
- Added append-only `ActivationIntent=12`. Journal histories now permit `AuthorityCommitted -> ActivationIntent -> Activated`, with `ActivationIntent -> ReconciliationRequired` for ambiguous callback outcomes; the legacy direct `AuthorityCommitted -> Activated` transition remains valid for older records.
- Journal-enabled target activation flushes the intent before invoking the host callback. A false result is retryable only under the documented no-publication/no-side-effect contract; an exception is treated as ambiguous, records `ReconciliationRequired` best-effort, and blocks retries. `Activated` is persisted only after callback success. If that append fails, the coordinator is blocked for host reconciliation.
- Added tests verifying intent visibility inside the callback, retry after a definite no-op failure, and quarantine/no-retry after an exception. Journal mode remains opt-in and does not replay activation after restart; production durable storage and host reconciliation are still required. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Block handoff coordinator after an unjournaled begin failure (2026-12-21)
- `RegionHandoffCoordinator::begin` already persists `Begun` before migration preflight. If migration preflight failed and the subsequent `Aborted` append also failed, the return value was false but the coordinator remained reusable even though its durable history still ended at `Begun`.
- The coordinator now enters `journal_failed_` whenever it cannot persist that terminal `Aborted` record. It cannot start another transfer under an unresolved journal tail; the host must recover/reconcile the durable history first.
- Added a regression test with an offline target and a store that rejects exactly the second append: `Begun` remains durable, `Aborted` is absent, recovery can read the incomplete tail, and the same coordinator refuses reuse.
- This handles a definite preflight failure plus failed journal closure. It does not automatically reconcile directory state after process restart and does not add a production durable store. No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.


### Add read-only handoff recovery assessment (2026-12-21)
- Added `RegionHandoffRecovery.h` with a pure assessment function that compares the latest validated journal event with the authoritative region lease and the local route.
- The result distinguishes pre-fence host decision, pending abort release, authority-commit intent not reflected by the lease, committed authority awaiting activation, terminal abort/activation, absent history, and inconsistent state.
- The assessment is deliberately read-only: it does not repair routing, replay source freeze/unfreeze callbacks, activate target state, or mutate the authority store. A host must make an explicit recovery decision after inspecting its persisted world/staging state.
- Added deterministic tests for mismatched activation history, unapplied authority intent, committed-but-not-activated state, both terminal outcomes, and missing history.
- This is not full crash recovery: the in-memory authority implementation and test journal are not durable, snapshot bytes/staging are not persisted by this change, and no callbacks are replayed. No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.


### Require host inspection for ambiguous handoff reconciliation records (2026-12-21)
- A journal ReconciliationRequired marker does not encode which side effect was in flight. Recovery assessment now returns ReconciliationRequiredNeedsHostInspection regardless of whether the current lease/route still point to the source or have moved to the target; it no longer guesses that authority commit was or was not applied.
- The assessment also verifies that the route belongs to the journaled region, rejects unknown event values, and includes its direct standard-library dependency for epoch overflow checks.
- Added regressions for ambiguous reconciliation on both sides of the authority boundary, target-side AuthorityCommitIntent, and a mismatched route region. The assessment remains read-only and requires host inspection; no automatic replay or repair is performed.
- No local build/test was run. Exact-head CI is required; no PR/merge; master remains untouched.


### Align repeated-reconnect process wait with target observation deadline (2026-12-21)
- Windows mTLS CI exposed a test-harness timeout mismatch in the repeated peer reconnect scenario: the peer-10 target intentionally observes reconnects for up to 35 seconds, but the parent process waited only 30 seconds after the client completed. On a slow runner, the parent could time out while the target was still executing its valid observation window.
- Increased only the repeated peer-10 target wait to 45 seconds, preserving the target's 35-second behavioral deadline and leaving the stable peer's shorter wait unchanged. Also corrected the diagnostic newline character literal so timeout diagnostics do not append a multi-character constant to the exit code.
- The previous exact-SHA run passed Linux GCC, GCC ASan, Clang, Windows MSVC, and Linux mTLS; only the Windows mTLS separate-process test failed at this parent wait. No local build/test was run; exact-head CI is required. No PR/merge; master remains untouched.


### Preserve ambiguous recovery classification when authority observations are unavailable (2026-12-21)
- Moved the ReconciliationRequired classification ahead of lease/route validation. A missing or temporarily unavailable authority lease or local route is not evidence that the earlier side effect did not happen; it must not downgrade an ambiguous journal marker to an ordinary StateMismatch.
- Added a regression proving that ReconciliationRequired still requires host inspection when both lease and route observations are absent. Other journal events continue to require valid, matching authority and route observations.
- No local build/test was run; exact-head CI is required. No PR/merge; master remains untouched.


### Set the intended journal event in the unavailable-observation recovery regression (2026-12-21)
- Exact-head CI for `abf0f60` found the new regression invoked the assessment while its record still contained `ActivationIntent`; the assertion expected the special `ReconciliationRequired` disposition without setting that event.
- Corrected the test setup to set `ReconciliationRequired` immediately before the null-lease/null-route assertion. The production recovery classification was already correct; this was a regression-fixture defect.
- The same single unit-test assertion caused failures in Linux GCC, GCC ASan, Clang, and Windows MSVC. The two dedicated OpenSSL mTLS jobs passed.
- No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.


### Add durable region snapshot storage contract and restart restoration (2026-12-21)
- Added `IRegionStateSnapshotStore` with an explicit three-way write result: Durable, NotWritten, and Indeterminate. A durable adapter must flush the complete manifest and payload; identical writes for a transfer ID are idempotent and conflicting records must be rejected.
- The receiver can persist a fully received, checksum-verified and decoded payload before a host staging callback. It can also restore a stored payload after process restart, revalidating manifest identity, bounds, checksum and snapshot decoding before making it available for explicit host staging.
- Added an opt-in `RegionHandoffCoordinator` constructor that requires both the durable journal and snapshot store; in this mode `stage_snapshot` persists the payload before invoking host staging. An indeterminate store result quarantines the receiver and blocks the coordinator.
- Added simulated restart coverage for the crash window after durable snapshot write but before the journal's `SnapshotStaged` milestone, plus an indeterminate-write quarantine test. Restoration deliberately does not replay host callbacks or publish live state; the host must inspect its staging state and explicitly perform idempotent staging/reconciliation. Snapshot deletion/retention is intentionally left to a journal-aware durable-store policy.
- The in-memory test store is not a production persistence adapter. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Tighten durable snapshot store idempotency regressions (2026-12-21)
- Strengthened the in-memory snapshot-store test adapter so an existing transfer ID is idempotent only when every manifest field and the payload match exactly; a reused ID with any changed identity/size/count field returns `NotWritten`.
- Added regressions for conflicting source epoch, entity count and chunk count, plus exact retry acceptance.
- Added restart-restore tests proving corrupted payload bytes and a stored manifest targeting a different server are rejected.
- This is test-adapter and validation coverage only. It does not provide a production durable backend; no local build/test was run. Exact-head CI is required. No PR/merge; `master` remains untouched.

### Expose Windows child-process mTLS test diagnostics (2026-12-21)
- The Windows process launcher does not inherit stdout/stderr handles, so failing child-server assertions were invisible in CTest output.
- Repeated-reconnect server failures now persist their bounded summary beside the ephemeral port file; the parent prints it when the child exits unsuccessfully and removes the diagnostic file during cleanup.
- This improves failure observability without changing control-plane behavior or weakening assertions. Exact-head CI is required; no local build/test was run.


### Add atomic filesystem-backed region snapshot store (2026-12-21)
- Added FileRegionStateSnapshotStore, a concrete IRegionStateSnapshotStore adapter with one immutable record per transfer ID. The versioned record stores the complete manifest, payload, payload checksum, and a second checksum covering the complete on-disk record.
- POSIX writes use an exclusive temporary file, complete-write loop, fsync on the file, atomic no-replace link, temporary-file removal, and fsync on the containing directory. Windows writes use CREATE_NEW, complete WriteFile loops, FlushFileBuffers, and MoveFileExW(MOVEFILE_WRITE_THROUGH) without replace semantics.
- Repeated writes are accepted only when every manifest field and payload byte match. Conflicting transfer-ID reuse is rejected; malformed, truncated, oversized, or checksum-damaged records are not returned by read. The adapter enforces a configurable maximum record size.
- Added filesystem tests for durable write/read across store-instance recreation, exact idempotent retry, conflicting identity rejection, receiver restore, and record corruption detection.
- This is a local-filesystem adapter, not a distributed/replicated storage system. Deployments must use a filesystem with the documented atomicity and flush guarantees; network filesystems and unusual mount configurations are not assumed safe. Directory provisioning and backup/retention policy remain host responsibilities. No local build/test was run; exact-head CI is required. No PR/merge; master remains untouched.

- Follow-up hardening: the filesystem adapter now validates configured record-size bounds against stream offsets, handles destination existence-query errors as `Indeterminate`, checks Windows handle-close failure, and includes a concurrent multi-instance identical-writer test proving the filesystem publication path converges on a single immutable transfer record.


## 11. Repository update — 2026-12-21 (filesystem publication test correction)

- CI run #1310 for `16df5a9e11d753b65570bcb0d0f99e2701938d88` completed with failure on Linux GCC, Linux Clang, Linux GCC ASan, and Windows MSVC. All four failures were the same assertion in `dwe_region_state_transfer_tests`: it attempted to read transfer ID 9101 after restart, but the test never actually issued the concurrent writes that were supposed to create that record.
- Both OpenSSL mTLS jobs passed; all failures were isolated to this missing test setup, not compilation or mTLS.
- Correction: add the missing 8-thread test using eight independent filesystem-store instances writing an identical immutable record under transfer ID 9101. Each result must be Durable, and the existing post-reopen assertion verifies the published record.
- No local build/test was run. Exact-SHA CI for the correction is pending. No PR/merge; master remains untouched.


### Add read-only snapshot-store inventory and verification (2026-12-21)
- Added `scan_files()` to the filesystem snapshot adapter. It inventories regular files without deleting or modifying them, classifies recognized snapshot/temp names, records sizes and transfer IDs, and verifies final `.dwss` records using the existing complete-record and payload checksums.
- Invalid/truncated final records remain visible as unverified snapshot entries; temporary files are listed but never automatically removed. Unrelated files and non-regular entries are not treated as snapshots.
- Directory enumeration and metadata errors are surfaced as `std::system_error`; a partial scan is not silently reported as complete.
- Added tests for valid, checksum-damaged, truncated, temporary, and unrelated files. No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.


### Resolve Windows concurrent snapshot publication conflicts from destination state (2026-12-21)
- Windows CI exposed that concurrent identical writers could receive a failed no-replace `MoveFileExW` result whose error code was not sufficient to classify the race consistently.
- The Windows path now checks the destination after any failed move: a readable identical record returns Durable, a readable conflicting or existing-but-unreadable destination returns NotWritten, and only an absent destination with an otherwise unclassified error remains Indeterminate.
- The concurrency regression now prints the returned enum value before failing, preserving the assertion while making future platform-specific failures diagnosable.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Add read-only startup health classification for snapshot storage (2026-12-21)
- Added `inspect()` and a structured report with three explicit outcomes: Healthy, NeedsReconciliation, and Unreadable. Healthy requires every directory entry to be a verified regular snapshot; temporary, malformed, unknown, and non-regular entries require host/operator review.
- Filesystem enumeration/metadata failures are returned as Unreadable with the original error code, rather than being mistaken for an empty or healthy store.
- Inspection reuses the full-record verification path and never deletes, repairs, or adopts files. It is not cross-process exclusion and does not reconcile snapshots with the region journal; the host must perform that journal-aware decision.
- Added tests for a clean verified store, unknown-file detection/preservation, and an unavailable directory. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Add read-only journal-to-snapshot reconciliation report (2026-12-21)
- Exposed a copy of the journal's latest record per transfer so startup diagnostics can compare durable handoff milestones without exposing mutable journal state.
- Added a read-only reconciliation helper that compares verified snapshot inventory with journal transfer identity and snapshot sequence. It reports orphan snapshots, snapshots without a journal snapshot milestone, unreadable records, manifest mismatches, journal milestones with missing snapshots, unclassified store entries, and unreadable inventory.
- An unreadable inventory stops comparison rather than producing false missing-snapshot conclusions. The report never adopts, activates, repairs, or deletes files and does not infer that a transfer is safe to resume; host authority/route assessment remains a separate required check.
- Added unit coverage for clean match, orphan, missing snapshot, manifest mismatch, unreadable inventory, and non-mutation. No local build/test was run; exact-head CI is required. No PR/merge; master remains untouched.


### Correct missing-snapshot reconciliation regression fixture (2026-12-21)
- CI #1316 exposed that the missing-snapshot test retained the valid snapshot inventory entry while expecting a missing-record finding.
- Corrected the fixture to clear the inventory before evaluating the journal-only case. The implementation correctly treats an observed verified snapshot as present; no production behavior was changed.
- CI #1316: the same single assertion failed on Linux GCC, Linux Clang, Linux ASan, and Windows MSVC; both mTLS jobs passed. No local build/test was run. Exact-head CI is required; no PR/merge.


### Repair snapshot reconciliation fixtures and Windows publication race handling (2026-12-21)
- CI #1317 exposed a second fixture error: after clearing the inventory for the missing-snapshot assertion, later manifest-mismatch and damaged-snapshot assertions reused the now-empty vector. The fixture now restores the verified snapshot entry before those independent scenarios, so each assertion tests its intended condition and no out-of-bounds vector access occurs.
- Windows concurrent identical publication now retries reading the atomically published destination briefly after a failed no-replace move. If the destination exists but remains unreadable, the result is Indeterminate rather than incorrectly claiming NotWritten; readable identical content is Durable and readable conflicting content remains NotWritten.
- CI #1317: Linux GCC/Clang/ASan and Windows MSVC failed in the same region-state-transfer test executable; both OpenSSL mTLS jobs passed. The Windows job additionally exposed concurrent identical writers returning NotWritten during the publication race. This commit addresses both findings; exact-SHA CI is required. No local build/test was run; no PR/merge and master remains untouched.


### Combine snapshot and authority/routing startup assessments (2026-12-21)
- Added `RegionHandoffStartupAssessment.h` as a read-only composition of the existing journal-to-snapshot reconciliation and journal-to-authoritative-lease/local-route recovery assessment.
- Each latest transfer now receives its recovery disposition plus a separate snapshot-evidence consistency flag. Store-wide unreadable/needs-reconciliation health conservatively prevents per-transfer snapshot evidence from being marked clean.
- The aggregate requests host inspection whenever snapshot reconciliation is not clean or any transfer is non-terminal. Only journal-consistent terminal Aborted/Activated histories with clean snapshot inventory produce a consistent aggregate; this is diagnostic only and never authorizes automatic replay, route repair, authority transfer, or target activation.
- Added a regression covering a matching durable snapshot with a source-owned migrating route at the journaled epoch. It verifies the pre-fence disposition, clean snapshot evidence, and non-mutation of authority, routing, and snapshot storage.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Detect concurrent unresolved handoffs for the same region during startup (2026-12-21)
- Extended the read-only startup assessment to group non-terminal latest journal records by region and report regions with more than one unresolved transfer, including their transfer IDs.
- Terminal Aborted/Activated records are excluded so a valid later sequential migration is not mistaken for an active conflict.
- A cross-transfer conflict forces host inspection even if each individual transfer's lease/route assessment appears plausible. The assessment does not choose a winner, mutate authority/routing, replay callbacks, or touch snapshots.
- Added a regression with two distinct pending transfer IDs targeting the same region; it verifies conflict grouping and non-mutation of the route.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Classify conflicting transfer identities within a region startup conflict (2026-12-21)
- Startup conflict groups now retain the first observed expected source, target, and source epoch, and separately flag disagreement in each field across unresolved transfers for the same region.
- The region remains conflicted whenever multiple unresolved transfers exist, even if their identities match. The extra flags explain whether the ambiguity also includes competing sources, targets, or epoch expectations; they do not choose a winner or change authority/routing.
- Extended tests to verify a target-only disagreement and a three-transfer case with source, target, and source-epoch disagreement.
- Assessment remains read-only. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Expose lease and route divergence in startup assessment (2026-12-21)
- Each transfer startup assessment now records whether authoritative lease and local route observations exist, whether each matches the journal's source/source-epoch or target/next-epoch view, and whether lease owner/epoch disagree with the route.
- Missing lease/route observations or a lease-route disagreement force host inspection, independently of the recovery disposition. The diagnostic remains read-only and does not reconcile the local directory from the lease.
- Added coverage for a source-owned epoch-4 lease paired with a target-owned epoch-5 route, verifying the disagreement is explicit and unresolved.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Fix Windows snapshot publication preflight race (2026-12-21)
- CI #1323 showed that Windows MSVC could observe the final snapshot pathname during another writer's atomic publication, but fail to open it immediately. The early destination-exists check incorrectly returned NotWritten before reaching the later publication-race retry.
- The Windows preflight now retries reading an already-visible destination before classifying it. Identical verified content returns Durable; a readable conflicting record returns NotWritten; a destination that remains visible but unreadable returns Indeterminate. POSIX behavior is unchanged.
- The existing eight-independent-writer test covers this race. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Validate immutable region handoff journal milestones (2026-12-21)
- Extended append-time and recovery-time journal validation: once a snapshot sequence or final-delta sequence is recorded, later events must preserve the exact value. A final-delta sequence may first appear only on FinalDeltaSealed.
- Added lifecycle tests for a complete valid transfer, repeated events, changed snapshot sequence, changed final-delta sequence, conflicting terminal events, and recovery from an interrupted but valid journal prefix.
- Recovery remains validation-only: a valid interrupted prefix is exposed as the latest known state for host inspection; no callbacks, authority mutations, or automatic replay are performed.
- Exact-SHA CI is required; no local build/test was run. No PR/merge; master remains untouched.


### Scope startup snapshot evidence to the affected transfer (2026-12-21)
- Per-transfer startup assessment no longer treats every NeedsReconciliation inventory as proof that every transfer snapshot is inconsistent. A nonzero finding is attributed to its matching transfer; unrelated transfers retain clean snapshot evidence when the inventory was successfully observed.
- Store-wide failures remain fail-closed: unreadable inventory and findings with transfer ID zero invalidate per-transfer snapshot evidence globally. The aggregate assessment still requires host inspection whenever reconciliation is not clean.
- Added a two-transfer regression with one damaged snapshot and one verified snapshot, plus a store-wide unknown-entry case proving zero-ID findings taint all transfers.
- The assessment remains read-only; no replay, repair, route publication, or authority mutation is performed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Keep incomplete snapshot inventory fail-closed without findings (2026-12-21)
- Added a startup-assessment regression for a `NeedsReconciliation` inventory that contains no specific findings while a journaled transfer has not yet reached `SnapshotStaged`.
- Per-transfer snapshot evidence remains unknown/inconsistent rather than being marked clean solely because reconciliation produced an empty findings list. The aggregate continues to require host inspection based on the inventory health.
- Test-only hardening; no automatic recovery, replay, or mutation was introduced. No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.


### Cover all journal-bound snapshot manifest identity mismatches (2026-12-21)
- Extended snapshot reconciliation tests so an internally valid, durably stored snapshot is independently rejected when its manifest region, source server, target server, or source epoch differs from the durable handoff journal.
- The existing sequence-mismatch regression remains in place. Findings are checked against the exact transfer ID, so unrelated orphan inventory entries do not satisfy the assertions.
- Test-only coverage; reconciliation remains read-only and does not repair or adopt snapshots. No local build/test was run; exact-head CI is required. No PR/merge; master remains untouched.


### Reject duplicate snapshot identities during startup reconciliation (2026-12-21)
- Snapshot inventory reconciliation now detects multiple regular snapshot entries that parse to the same numeric transfer ID. This can occur with distinct filenames such as the canonical `9400.dwss` and an alias `00009400.dwss`.
- Every entry for a duplicated identity is excluded from manifest reconciliation; one transfer-scoped `StoreEntryNeedsReview` finding is emitted and the ID is still counted as observed, avoiding a misleading additional missing-snapshot finding.
- Added a regression proving that the reconciliation report and combined startup assessment both reject the duplicate identity and require host inspection. No file is selected, adopted, repaired, or deleted.
- No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.


### Preserve directory-iteration failures during snapshot inventory scans (2026-12-21)
- Corrected the snapshot inventory loop to check the error code immediately after advancing the filesystem directory iterator. Some standard-library implementations can move the iterator to its end state when increment reports an error; checking only at the start of the next loop iteration could therefore mistake a partial inventory for a complete scan.
- A failed advance now reliably throws into the existing inspection error path, producing `Unreadable` rather than a potentially incomplete `Healthy` or `NeedsReconciliation` report. The scan remains read-only.
- No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.


### Advance snapshot inventory scans past non-regular entries (2026-12-21)
- Fixed a non-terminating scan path: when the snapshot directory contained a directory or another non-regular entry, `scan_files()` recorded it and continued without advancing the directory iterator. The same entry could therefore be processed forever.
- Non-regular entries are still preserved as `Other` findings, but the iterator is now advanced and its error checked before continuing. Startup inspection can complete and classify the store as `NeedsReconciliation` instead of hanging.
- Added a filesystem regression that creates a nested directory alongside snapshot records and verifies that the inventory reports it as an unclassified non-regular entry.
- No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.



### Verify snapshot inventory entries only through canonical filenames (2026-12-22)
- Snapshot inventory no longer marks a numeric filename alias (for example, `00009101.dwss`) as verified merely because the canonical `9101.dwss` file is readable. Verification now requires the filename's numeric stem to match the canonical decimal representation of its transfer ID before reading the canonical record.
- Added a filesystem regression with a byte-identical alias beside a valid canonical snapshot. The canonical entry remains verified while the alias is explicitly unverified; existing duplicate-identity reconciliation still rejects the ambiguous pair.
- The scanner remains read-only and does not rename, adopt, or delete files. No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.



### Define snapshot startup reconciliation quiescence requirement (2026-12-22)
- Documented the consistency boundary between snapshot inventory inspection and the later per-transfer reads used by journal reconciliation. The store mutex is instance-local and does not pin filesystem objects across those operations.
- Startup reconciliation therefore requires snapshot writers to be stopped and the store directory to remain unchanged from inspection through reconciliation. The create-only API protects normal publishers, but external filesystem mutation is outside that guarantee.
- This is an explicit operational contract, not a claim that the current scanner is an atomic filesystem snapshot. No automatic locking, repair, adoption, or deletion was introduced. No local build/test was run; exact-head CI is required. No PR/merge; `master` remains untouched.


### Fix repeated mTLS reconnect test to abort only the intended peer (2026-12-22)
- Windows CI run #1343 exposed that the separate-process test applied the peer-11 abort action to any session that delivered a ping. In the two-peer scenario, a ping from the stable peer could consume one of the two abort slots while the service still aborted peer 11, producing incorrect session accounting and a flaky/failed assertion.
- The test now carries the authenticated server identity alongside deferred ping events and only records/requests an abort when the ping belongs to ServerID 11. Pongs and per-session accounting remain active for both peers.
- Also corrected a malformed combined include directive so <sstream> is included on its own preprocessing line.
- This is test-harness correction; production mTLS behavior is unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Add a durable append-only filesystem adapter for region handoff journal (2026-12-22)
- Added `FileRegionHandoffJournalStore`, a local append-only journal implementation for the existing `IRegionHandoffJournalStore` contract. Appends validate the fixed record size, serialize access with an OS file lock, flush record data before returning Durable, and report ambiguous partial/flush failures as Indeterminate.
- Recovery reads the complete byte stream and splits it into fixed-size records. A torn final record is preserved as a short record so the journal codec reports CorruptRecord; it is never silently discarded as a valid shorter history.
- The adapter enforces a configurable maximum journal size (default 256 MiB). Retention/compaction and backup remain host responsibilities. No automatic truncation or repair is performed.
- Added reopen/recovery and torn-tail tests. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.



### Report corrupt journal records without leaking the previous sequence (2026-12-22)
- Recovery now iterates with an explicit physical record index and clears `failed_sequence` when decoding fails. A malformed/torn record has no trusted sequence; previously the diagnostic could incorrectly retain the preceding valid record's sequence.
- Extended the file-backed torn-tail regression to require the failing record index and a zero/unknown failed sequence.
- This is diagnostic correctness only. Recovery remains fail-closed, and no truncation, compaction, replay, or automatic repair is performed.
- Journal compaction is intentionally still unsupported: current recovery requires the physical history to begin at sequence 1 and validates each transfer from its original Begun event. Retaining only latest milestones or deleting terminal histories would create gaps or erase identity history. Safe compaction needs a versioned, checksummed checkpoint/base-sequence format plus an atomic checkpoint-and-log replacement protocol before it can be enabled.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.



### Propose safe checkpointing for the region handoff journal (2026-12-22)
- Added ADR-0008 as a design-only decision record for versioned checkpoints, immutable log generations, and an atomically replaced manifest. The existing v1 append-only journal remains unchanged.
- The checkpoint must preserve one latest record and transfer-ID tombstone for every transfer, because current recovery rejects transfer-ID reuse even after terminal states. Compaction may discard historical transitions, not identity history.
- Defined the manifest as the rotation commit point, a fail-closed recovery order, v1 migration/rollback constraints, and required crash/fault-injection coverage.
- No checkpoint code, truncation, log rotation, migration, or cleanup was introduced. No local build/test was run; exact-head CI is required. No PR/merge; master remains untouched.


### Add owner-thread checkpoint capture for region handoff journal (2026-12-22)
- Added RegionHandoffJournal::create_checkpoint(generation) to capture the current trusted journal state and its exact last global sequence without requiring callers to assemble latest_records() and sequence metadata independently.
- Capture refuses generation zero and any journal whose recovery state is blocked. The result is validated through the checkpoint codec and retains every transfer identity, including terminal tombstones.
- The API is explicitly owner-thread-only: callers must quiesce appends while capturing; it does not add synchronization or publish a durable checkpoint file. Durable generations, manifest publication, and rotation remain deferred under ADR-0008.
- Added tests for empty capture, normal capture consistency, invalid generation, and refusal after failed recovery. No local build/test was run; exact-head CI is required. No PR/merge; master remains untouched.


### Persist immutable region handoff journal checkpoint generations (2026-12-22)
- Added FileRegionHandoffJournalCheckpointStore for create-only checkpoint files named by generation. Publication encodes and size-checks the checkpoint, writes a uniquely created temporary file, flushes it, reads it back and verifies the bytes, then publishes without replacing an existing generation.
- POSIX publication uses a same-directory hard link as the no-replace commit operation followed by a directory fsync; Windows uses MoveFileExW with MOVEFILE_WRITE_THROUGH. Ambiguous publication/cleanup/flush outcomes are reported as Indeterminate, not as durable success.
- Re-publishing identical bytes returns AlreadyExists; a different payload for an existing generation returns Conflict. Loading validates the complete checkpoint and embedded generation before changing the caller's output object.
- This is only an immutable generation-file primitive. It does not publish a manifest, coordinate checkpoint capture with journal appends, rotate log segments, migrate v1 journals, or garbage-collect files. Those operations still require the cross-process exclusion and crash protocol in ADR-0008. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Add versioned handoff journal manifest codec (2026-12-22)
- Added a fixed-size DWHM v1 manifest codec binding a manifest generation to checkpoint generation, log generation, base sequence, and checkpoint/log-segment content digests.
- The codec validates nonzero generation references, exact size, magic/version, and checksum; decode publishes output only after full validation. Digests reuse the journal FNV-1a checksum and are corruption detection, not cryptographic authentication.
- This is serialization and validation only. It does not write or atomically replace active/previous manifest files, validate referenced files on disk, coordinate append locks, or perform rotation/recovery selection. No local build/test was run; exact-SHA CI is required.


### Persist immutable region handoff journal log-segment generations (2026-12-22)
- Added `FileRegionHandoffJournalLogSegmentStore` for immutable `log-segment-<generation>.dwhl` files. Publication writes a unique temporary file, flushes it, reads it back byte-for-byte, and uses no-replace publication (POSIX hard link + directory fsync; Windows MoveFileExW with WRITE_THROUGH).
- Identical generation retries are idempotent; different bytes for an existing generation are rejected as Conflict. Loading requires manifest-supplied generation, base sequence and digest, validates the DWHL codec and only then updates caller output.
- Added codec/store tests for round-trip, durable publication, idempotency, generation conflict, wrong base, wrong digest, corruption and unchanged output on failed loads. Manifest test data now binds the actual encoded segment digest.
- This remains an immutable file primitive: no append integration, shared journal lock, manifest-driven recovery coordinator, rotation, migration or garbage collection. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Manifest-driven region handoff generation recovery (2026-12-22)
- Added `FileRegionHandoffJournalGenerationRecovery.h`: tries active then previous manifest candidates; verifies referenced checkpoint generation/base/canonical digest and log segment generation/base/digest; replays the segment suffix using existing checkpoint recovery.
- Recovery is staged in a temporary journal. The live journal is replaced only after a complete candidate succeeds. Invalid active data falls back to previous; if all candidates fail, existing live state remains unchanged.
- Added filesystem integration tests for previous-generation fallback and fail-closed behavior preserving a pre-existing journal when no candidate is recoverable.
- Caller must still hold the shared exclusive cross-process journal/recovery lock. Segment append/rotation, lock integration, v1 migration and garbage collection remain unimplemented. No local build/test was run; exact-SHA CI is required.


### Fall back from a corrupt active handoff checkpoint generation (2026-12-22)
- Extended manifest-driven generation recovery integration coverage: after publishing two complete generations and advancing the manifest, the active checkpoint file is overwritten with malformed bytes while the previous generation remains intact.
- Recovery must reject the active checkpoint and restore the previous checkpoint plus its validated log suffix. This complements the existing missing-active-segment fallback and verifies that a present-but-corrupt checkpoint is not treated as usable.
- Test-only hardening; recovery remains fail-closed and does not repair or overwrite corrupt generation files. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Add explicit cross-process handoff journal coordination lock (2026-12-22)
- Added `FileRegionHandoffJournalCoordinationLock`, a separate RAII lock-file primitive for serializing a complete journal-wide transaction across processes. POSIX uses non-blocking exclusive `flock`; Windows uses `LockFileEx` with fail-immediately semantics.
- The lock is deliberately separate from store-local append/read locks. A caller can hold it across recovery, checkpoint/segment validation, append coordination and manifest publication without recursively acquiring the same lock through existing store methods.
- Added a test proving a second independent handle is excluded until the first releases the lock, after which acquisition succeeds.
- This is a coordination primitive only; existing append/recovery/publication entry points do not yet acquire it automatically. Callers must explicitly hold the same lock-file path around the entire transaction. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Distinguish handoff coordination lock contention from I/O failure (2026-12-22)
- Added `try_lock_result()` with explicit `Acquired`, `AlreadyOwned`, `Busy` and `IoError` outcomes. Callers can distinguish expected contention from an OS locking failure.
- Kept `try_lock()` as a compatibility convenience returning true only for acquired/already-owned states.
- Extended tests for busy contention and repeated acquisition by the current owner. Locking remains opt-in: transaction entry points must still hold the shared lock explicitly. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Add blocking acquisition for handoff coordination transactions (2026-12-22)
- Added `lock()` alongside non-blocking `try_lock_result()`. The blocking operation waits for exclusive ownership on POSIX/Windows and reports `IoError` if the OS lock operation fails; repeated acquisition by the same object reports `AlreadyOwned`.
- Retained non-blocking acquisition for callers that need explicit back-pressure through `Busy`. Both APIs share the same ownership state and RAII release behavior.
- Added tests for blocking acquisition and repeated acquisition. The lock remains an opt-in primitive; transaction entry points still need to hold it across the full recovery/append/manifest sequence. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Enforce coordination lock for manifest-driven handoff recovery (2026-12-22)
- Changed the manifest-driven generation recovery API to require a `FileRegionHandoffJournalCoordinationLock` reference and return `LockNotHeld` without inspecting or publishing a generation when the caller does not own the lock.
- Updated recovery integration tests to verify the unlocked rejection, successful recovery while holding the lock, previous-generation fallback and unchanged live state when no generation is recoverable.
- This enforces the journal-wide lock at the generation-recovery boundary only. It does not yet serialize every append, checkpoint capture, segment publication or manifest publication entry point; callers must keep the same lock held across the full transaction. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Require the journal-wide lock for manifest publication (2026-12-22)
- `FileRegionHandoffJournalManifestStore::publish` now requires the same coordination-lock object used by generation recovery and returns `LockNotHeld` before reading or replacing manifest files when the caller does not own it.
- Updated manifest-store and generation-recovery integration tests to prove unlocked publication is rejected and all active/previous manifest updates occur while the journal lock is held.
- This is an API-level guard at manifest publication and generation recovery boundaries. It does not automatically lock journal append, checkpoint capture or immutable checkpoint/log segment publication; the transaction owner must retain the same lock across those operations. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Correct lock ownership setup in generation-recovery tests (2026-12-22)
- Fixed the manifest-driven recovery integration test to release the coordination lock before asserting that recovery rejects an unlocked caller, then reacquire it before the successful recovery path.
- Fixed the corrupt-active-checkpoint fallback test to assert that the already-held lock remains owned instead of attempting a second acquisition and incorrectly expecting `Acquired`. Repeated acquisition by the same lock object correctly returns `AlreadyOwned`.
- Production locking behavior is unchanged; this corrects test setup and assertions. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Recovery test lock release ordering correction (2026-12-22)
- Explicitly release the coordination lock after publishing both manifests and before asserting recovery rejects an unlocked caller; reacquire it before the successful recovery attempt.
- The corrupt-generation fallback test checks existing ownership instead of making a duplicate acquisition.
- Test-only correction; production behavior unchanged. Exact-SHA CI is required.


### Diagnose repeated inbound mTLS reconnect on Windows (2026-12-22)
- The Windows OpenSSL integration run showed the repeated-abort target recorded two inbound pings/aborts but only one replacement authentication, while the client-side repeated-reconnect test completed.
- Added server-side authenticated-session sequence to the child-process diagnostic file so the next exact-SHA run distinguishes a missing third handshake from a missing third application frame.
- Diagnostic-only test instrumentation; no production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Require journal-wide coordination lock for durable journal append (2026-12-22)
- Extended the journal-store append contract to carry the shared `FileRegionHandoffJournalCoordinationLock` without forcing in-memory stores to acquire filesystem locks.
- The file-backed append adapter now rejects direct or journal-mediated writes unless the caller supplies the currently owned journal-wide lock; it returns a distinct `LockNotHeld` result before opening or modifying the journal file.
- Updated file-backed journal integration coverage to verify unlocked rejection and successful ordered appends while holding the same lock. The generation-recovery suffix adapter and in-memory test store implement the expanded interface.
- This enforces the append boundary, but callers must still hold the lock continuously across append, checkpoint/segment publication, manifest publication and recovery. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Durable journal append refresh across processes (2026-12-22)
When a caller supplies and owns the journal-wide coordination lock, `RegionHandoffJournal::append` now reloads and validates the durable journal before assigning the next sequence. This prevents a second server process with a stale in-memory journal from reusing an existing global sequence or missing a transfer-ID tombstone. The refresh and append occur while the same caller-owned cross-process lock remains held. A file-backed two-writer test verifies sequence 1 then sequence 2 from two independent journal instances. This does not replace the separate checkpoint/manifest rotation transaction; it hardens the append boundary.


### Verify recovery across failed generation commit (2026-12-22)
- Extended publisher fault-injection tests to execute generation recovery after a simulated manifest publication failure and verify the previously committed generation remains loadable.
- Added a second recovery assertion after retry commits the new manifest, proving recovery switches to the newly committed generation only after the commit point is published.
- Removed duplicate checkpoint/segment codec work in the publisher: each payload is now encoded once and those exact bytes are used for validation and manifest digests.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Exercise durable generation publication failures and retries (2026-12-22)
- Made the generation publisher accept store-compatible adapters so unit tests can deterministically inject checkpoint, log-segment and manifest publication failures without relying on fragile filesystem permissions or changing production stores.
- Added failure-path coverage: checkpoint failure stops before later stages; segment failure can leave only an unreferenced checkpoint; manifest failure can leave both immutable files while preserving the previous committed manifest.
- Added retry checks proving identical immutable generations are reused and a later attempt can publish the manifest commit point. Recovery candidates do not advance until manifest publication succeeds.
- This is a testability seam, not a production failpoint or a change to filesystem durability semantics. The host still owns consistent checkpoint/suffix capture under the journal-wide lock. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Durable generation publication transaction (2026-12-22)
Added a generation publisher that requires the journal-wide lock, validates the checkpoint/segment base relationship, durably publishes immutable checkpoint and log-segment files first, and publishes the manifest last as the single recovery-visible commit point. Failed pre-commit publication leaves only unreferenced immutable files; recovery continues to use the previous manifest. Repeated publication of the same committed generation is idempotent. The host remains responsible for capturing a consistent checkpoint/segment while appends are quiesced under the same lock.


### Repair a corrupt active handoff manifest without losing fallback (2026-12-22)
- Manifest publication can now recover from a decodable-file corruption in `manifest.active.dwhm`: it validates the existing previous manifest, requires the replacement generation to be newer, and atomically replaces only the active file.
- The corrupt active bytes are never copied over the last known-good previous manifest. An unreadable previous file returns Indeterminate; a present but invalid previous manifest fails closed. Normal valid-active rotation semantics are unchanged.
- Added regression coverage proving a corrupt active manifest can be replaced while the previous valid generation remains the fallback candidate. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Distinguish truncated active manifest from manifest I/O failure (2026-12-22)
- CI exposed that the fixed-size manifest reader classifies a truncated active manifest as an I/O failure before recovery can treat it as corrupt data.
- Publication now checks the file size after a failed fixed-size read: a size other than the encoded 64 bytes enters the corruption-repair path; an inaccessible file or a correctly sized file that cannot be read remains Indeterminate.
- The previous valid manifest is still validated and preserved before replacing the active manifest. Regression test added in the preceding commit now exercises this exact truncated-file case.


### Refuse handoff manifest repair when the previous fallback is corrupt (2026-12-22)
- Extended manifest-store regression coverage for the fail-closed repair boundary: when the active manifest is truncated and the previous manifest has a valid fixed size but fails its checksum, publication returns `InvalidManifest`.
- The test verifies neither active nor previous bytes are replaced and no recovery candidate is exposed. This protects the last-known-good fallback rule from silently accepting a corrupt backup.
- Production behavior is unchanged; no local build/test was run. Exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject stale repair of a corrupt active handoff manifest (2026-12-22)
- Added a regression case where the active manifest is truncated but the previous manifest is valid at generation 3; attempting repair at generation 3 must return `StaleGeneration`.
- The test confirms the corrupt active file and valid previous fallback remain unchanged after rejection, before a later newer generation successfully repairs the active manifest.
- Test/documentation-only change. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fail closed on ambiguous handoff generation-file reads (2026-12-22)
- Added typed read outcomes for immutable checkpoint and log-segment generations: Loaded, Missing, InvalidData, and IoError. Existing boolean load APIs remain as compatibility wrappers.
- Generation recovery now treats missing or verifiably invalid candidate data as eligible for previous-generation fallback, but returns Indeterminate on filesystem/read I/O errors instead of silently rolling back while the active generation may still be valid.
- Added recovery integration tests using existing directory paths as unreadable checkpoint and segment fixtures. Both cases verify Indeterminate and preserve the caller's live journal unchanged; existing truncated/corrupt data fallback tests remain in place.
- Manifest candidate reads still use their earlier boolean interface and are a separate hardening follow-up. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Fail closed on ambiguous handoff manifest reads (2026-12-22)
- Extended the shared typed file-read result to manifest candidate loading: missing manifests, invalid/truncated bytes, and filesystem/read I/O errors are now distinct.
- Recovery skips only verifiably invalid candidates and falls back to the previous manifest when appropriate. If either candidate cannot be inspected due to an I/O error, recovery returns Indeterminate and leaves the live journal unchanged.
- Manifest publication and temporary-file verification now use the same classification, preventing an unreadable active/previous manifest from being mistaken for corrupt data during repair.
- Added a generation-recovery integration test with an active manifest path that is present but unreadable; it verifies Indeterminate and unchanged live state rather than falling back.
- Existing bool load_candidates API remains as a compatibility wrapper. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Classify occupied oversized handoff generations as immutable conflicts (2026-12-22)
- Checkpoint and log-segment publication now consume the typed read result for an existing generation path: identical bytes remain idempotent, different/oversized bytes return Conflict, and an actual read/status I/O failure returns Indeterminate.
- Removed the follow-up boolean path-existence probe, which collapsed invalid data and filesystem errors into a single ambiguous outcome and performed a second path lookup.
- Added regression tests for oversized pre-existing checkpoint and segment files. Publication must report Conflict and preserve the occupied generation bytes/size rather than treating it as an I/O failure or attempting replacement.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Reject non-regular handoff generation files before reading (2026-12-22)
- Checkpoint, log-segment and manifest readers now inspect the path without following symlinks and reject non-regular objects before attempting content reads.
- POSIX opens use O_NOFOLLOW and O_NONBLOCK, then verify the opened descriptor is a regular file with fstat. This closes the FIFO blocking hazard and narrows path-swap races between metadata inspection and open.
- Added POSIX regression coverage using named pipes at active checkpoint, segment and manifest paths; each read must return IoError promptly rather than blocking or accepting non-file content.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Fix FIFO regression test checkpoint type (2026-12-22)
- Corrected the FIFO test output variable to use the existing `RegionHandoffJournalCheckpoint` type; the prior test-only typo prevented Linux GCC, Clang, ASan and Linux mTLS builds from compiling.
- Re-run exact-SHA CI is required; no local build/test was run. No PR/merge; master remains untouched.

### Verify Windows handoff file handles against reparse-point races (2026-12-22)
- Windows checkpoint, log-segment and manifest readers now open with `FILE_FLAG_OPEN_REPARSE_POINT`, then validate the opened handle with `GetFileType`, `FileAttributeTagInfo` and `FileStandardInfo` before reading.
- Reparse points and directory handles are rejected on the opened object itself, closing the gap where a path could be swapped to a reparse point after `symlink_status` but before `CreateFileW`.
- Exact-SHA CI is required; no local build/test was run. No PR/merge; master remains untouched.


### Correct sequence in journal symlink append fixture (2026-12-22)
- CI for commit `6ec87c1c05d36a8eea153208706f78bf8bd79b6a` exposed that the journal symlink append test attempted to encode a record with the default sequence value of zero.
- The journal codec correctly rejects sequence-zero records before the file store is called, so the assertion did not actually exercise symlink rejection. The fixture now sets sequence 1 before encoding, allowing the test to reach the append adapter and verify its `NotWritten` result.
- Production symlink/reparse-point handling is unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject symlinked journal coordination lock files (2026-12-22)
- Hardened `FileRegionHandoffJournalCoordinationLock` construction so the lock path itself cannot resolve through a symlink/reparse point or a non-regular filesystem object.
- Windows opens with `FILE_FLAG_OPEN_REPARSE_POINT` and validates disk handle type, reparse attributes, and non-directory metadata before allowing lock operations.
- POSIX opens with `O_NOFOLLOW | O_NONBLOCK`, then validates the descriptor with `fstat` and `S_ISREG`.
- Added a cross-platform symlink fixture asserting that construction rejects a linked coordination-lock path.
- The lock remains a persistent regular file; existing cross-process locking semantics are unchanged. CI must validate Linux, Windows, and sanitizer builds.


### Reject invalid handoff generation metadata before publication side effects (2026-12-22)
- Extended generation-publisher preflight regression coverage for a zero manifest generation, zero checkpoint generation, and zero log-segment generation.
- Each invalid input must return InvalidGeneration before either immutable checkpoint or segment file is written. The zero-manifest case uses fresh generation IDs so the absence assertions do not accidentally inspect files created by the preceding successful publication. This verifies the publisher validates the complete generation tuple before beginning its checkpoint → segment → manifest sequence.
- Test/documentation-only change. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Repair zero-checkpoint generation test fixture declaration (2026-12-22)
- Restored the dedicated `invalid_checkpoint_generation` fixture used by the zero-checkpoint-generation preflight case. The prior fixture-isolation edit renamed its declaration while leaving the later assertion call-site unchanged, causing a compile error across Linux, Windows, and OpenSSL CI builds.
- Test/documentation-only correction. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Correct zero-manifest preflight artifact assertions (2026-12-22)
- The first CI run after isolating the zero-manifest fixture showed that its absence assertions still referenced generation 71/81, which had already been published by the preceding success-path test. Updated them to check the actual attempted generation files 72/82.
- The zero-manifest case now verifies that its own checkpoint and segment are not written; the prior successful generation remains valid. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject stale publication when the active handoff manifest is missing (2026-12-22)
- The manifest store now applies the same previous-generation validation when the active file is missing as when it is corrupt. A retained valid previous manifest remains the generation floor; a publication at or below it is rejected as StaleGeneration.
- Added regression coverage for deleting active while retaining previous, verifying stale rejection preserves the previous candidate and a strictly newer generation can repair the active slot. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve manifest origin in generation recovery results (2026-12-22)
- Manifest candidate loading now optionally reports how many valid candidates came from the active slot, without changing existing call sites. Generation recovery uses that origin count instead of assuming candidate index zero is always active.
- Added regression coverage where the active manifest is removed and recovery succeeds from the only remaining previous manifest; the result must be RecoveredPrevious. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Require the journal-wide lock for checkpoint capture (2026-12-22)
- `RegionHandoffJournal::create_checkpoint` now requires the same cross-process coordination lock used by durable append, generation publication and recovery, and refuses capture when the lock is not owned.
- The API still requires the journal owner thread to quiesce local appends during capture; lock ownership alone does not make unsynchronized in-process mutation safe.
- Added regression coverage for unlocked rejection, successful locked capture, zero generation and recovery-required rejection. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Refresh durable journal state before checkpoint capture (2026-12-22)
- `RegionHandoffJournal::create_checkpoint` now requires the journal store as well as the owned cross-process coordination lock, and performs a full recovery read while the lock is held before copying checkpoint state.
- This prevents a process with a stale in-memory journal cache from publishing a checkpoint that omits records appended by another process since its last local recovery.
- Added regression coverage that seeds a second writer's durable append after the original instance's last update and verifies checkpoint capture includes the new transfer and global sequence. Local tests were not run; exact-SHA CI is required. No PR/merge; `master` remains untouched.



### Isolate checkpoint refresh regression fixtures (2026-12-22)
- The new cross-process refresh test had appended its synthetic second transfer to the shared in-memory store used by later checkpoint codec and generation-recovery tests. That contaminated their one-transfer terminal-tombstone fixture and caused cascading recovery failures.
- Split the test into two independent paths: preserve the original one-transfer checkpoint fixture, and run stale-cache refresh against a separate journal/store pair. The regression still proves checkpoint capture observes the external writer's second transfer and sequence 9 without mutating unrelated fixtures.
- Test-only isolation; production checkpoint and recovery behavior is unchanged. Exact-SHA CI is required; no local build/test was run. No PR/merge; `master` remains untouched.


### Reject invalid checkpoint generation before journal refresh (2026-12-22)
- RegionHandoffJournal::create_checkpoint now rejects an unowned lock or generation zero before reading/recovering the journal store. Previously generation zero still triggered a full recovery read before returning failure, creating needless I/O and potentially clearing a previously trusted in-memory view if the read failed.
- Extended the in-memory test store with a read counter and asserted that generation-zero capture performs no read and leaves the empty journal trusted and unchanged.
- Production behavior for valid generations is unchanged; exact-SHA CI is required. No local build/test was run. No PR/merge; master remains untouched.


### Validate checkpoint-relative journal suffix before generation publication (2026-12-22)
- Generation publisher preflight now validates the proposed log segment by replaying its encoded records against the supplied checkpoint using the same recovery state machine as durable recovery.
- This rejects contiguous, correctly checksummed suffixes that nevertheless contain transfer-ID identity conflicts or illegal handoff event progression, before immutable checkpoint/segment files or the manifest are written.
- Added a regression using a structurally valid but illegal Begun → Activated transition and asserted no generation artifacts are created. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Verify immutable generation collision cannot advance manifest (2026-12-22)
- Added publisher-level integration coverage for a pre-existing log-segment generation whose bytes differ from the requested payload.
- The publisher may leave the newly written checkpoint as an unreferenced immutable artifact, but it must stop before manifest publication. The test verifies the previous manifest remains the only recovery candidate and recovery still loads the prior committed generation.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Verify immutable checkpoint collision cannot advance manifest (2026-12-22)
- Added publisher-level integration coverage for a pre-existing checkpoint generation whose bytes differ from the requested payload.
- The publisher must stop at the checkpoint stage: it must not write the proposed log segment or publish a new manifest. The test verifies the previous manifest remains the only recovery candidate and recovery still loads the previously committed generation.
- This complements the immutable log-segment collision regression and covers both immutable inputs to the generation transaction. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Verify stale publisher generation leaves recovery manifest unchanged (2026-12-22)
- Added publisher-level coverage for a stale manifest generation after a newer generation is already active.
- The publisher may prepare immutable checkpoint and segment files, but the manifest store rejects the stale generation. The test verifies the active/previous manifest candidates are unchanged and recovery continues from the committed active generation, ignoring the orphan immutable files.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Verify idempotent recovery after a lost generation-publication acknowledgement (2026-12-22)
- Added a publisher-level fault-injection case where the manifest store durably commits the active manifest but the adapter reports an indeterminate outcome, modeling a lost acknowledgement after commit.
- The test verifies recovery discovers the newly committed generation and an exact retry returns AlreadyCurrent without changing the active manifest. This covers the crash/retry boundary where the caller cannot know whether the commit point was reached.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Verify retries after lost immutable checkpoint and log-segment acknowledgements (2026-12-22)
- Added publisher-level fault injection where checkpoint or log-segment publication durably creates its immutable generation file but the caller receives an Indeterminate result.
- The checkpoint case verifies later stages are not attempted, then an exact retry accepts the identical immutable checkpoint and completes publication.
- The segment case verifies the active manifest remains unchanged after the ambiguous segment result, then an exact retry accepts the existing immutable segment and commits the new manifest. Recovery is checked after both successful retries.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Correct exact-transaction retry after pre-commit manifest uncertainty (2026-12-22)
- Corrected the generation-publisher test so the retry after an injected pre-commit manifest `Indeterminate` republishes the same checkpoint, log segment, and manifest generation that produced the ambiguous result.
- The previous assertion accidentally retried an earlier, unrelated failed manifest transaction, leaving the ambiguous transaction untested. The corrected test proves its already-published immutable files can be reused and its exact manifest transaction committed.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Align stale-manifest regression with exact retry generation (2026-12-22)
- The exact retry test now commits manifest generation 3. Updated the following stale-generation regression to assert that generation 3 remains active when generation 2 is rejected; the old assertion still expected generation 2 from the previous test sequence.
- CI for parent 5e43e1543e979de8381ee54bad49be8b28e8f0ba exposed this single failing assertion in the journal test across GCC, Clang/ASan and MSVC test runs. Build completed; 46 of 47 CTest cases passed, with this assertion the reported failure.
- No local build/test was run. Exact-SHA CI is required; no PR/merge and master remains untouched.


### Reject checkpoint-relative transfer identity conflicts before publication (2026-12-22)
- Added publisher-level coverage for a structurally valid, contiguous suffix whose legal next event reuses a checkpoint transfer ID but changes the transfer's immutable region identity.
- The generation publisher must reject the candidate through checkpoint-relative journal recovery before writing either immutable generation file or publishing a manifest. This complements the existing illegal-event-progression preflight test.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Publisher preflight covers every immutable transfer identity field (2026-12-22)
- Extended generation-publisher regression coverage beyond region changes: a contiguous, legal `SnapshotStaged` suffix reusing a checkpoint transfer ID is independently rejected when source server, target server, or source epoch differs.
- Each case asserts rejection occurs before either immutable checkpoint or log-segment file is created. This exercises the full transfer identity tuple through checkpoint-relative recovery validation.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject generation publication at exhausted journal sequence (2026-12-23)
- Added boundary coverage for a checkpoint whose last global sequence is UINT64_MAX.
- The checkpoint codec accepts this persisted value, while the log-segment codec correctly rejects it as a base because no following sequence is representable. Direct checkpoint recovery also rejects it as InvalidCheckpoint before computing base + 1.
- The publisher rejects the generation before writing immutable checkpoint or segment files.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Fix codec names in exhausted-sequence publisher regression (2026-12-23)
- Corrected the checkpoint and log-segment codec type names used by the UINT64_MAX publication test. CI for parent 513d63550fcc9a49734fbc3f5385bc80e1eaca86 showed this compile-only failure consistently across GCC, Clang, MSVC and mTLS builds.
- CI then exposed an incorrect assumption in the regression: the log-segment codec intentionally rejects UINT64_MAX as a base sequence. Updated the test to assert that contract, directly verify recovery reports InvalidCheckpoint, and retain the publisher no-write assertion.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Cover final representable journal sequence before exhaustion (2026-12-23)
- Added the complementary UINT64_MAX-1 boundary case. A checkpoint and empty suffix at this base are valid and publishable; recovery advances next_sequence to UINT64_MAX without wrapping.
- Both direct journal append and post-generation-recovery append must refuse further records while leaving the recovered state unchanged.
- The UINT64_MAX checkpoint remains rejected as an invalid recovery base. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Verify corrupt active manifest fallback (2026-12-23)
- Added a recovery regression for a present but structurally corrupt active manifest. Recovery must skip verifiably invalid bytes and load the previous complete generation; this is distinct from an ambiguous I/O failure, which remains fail-closed as Indeterminate.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Verify corrupt previous manifest handling (2026-12-23)
- Added a regression proving that a structurally corrupt previous manifest is skipped when the active manifest and its referenced generation are valid. Recovery must return RecoveredActive rather than treating the unusable fallback candidate as a reason to reject the active generation.
- The test restores the previous manifest fixture before subsequent fallback tests. No local build/test was run; exact-SHA CI is required.


### Fix corrupt-previous-manifest regression enum name (2026-12-23)
- Corrected the recovery result enum in the new test to the declared `RegionHandoffJournalGenerationRecoveryResult` type. CI for the parent commit exposed the typo during compilation on GCC, Clang, MSVC and both OpenSSL mTLS builds.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Verify recovery with no usable manifest candidates (2026-12-23)
- Added coverage for both active and previous manifest files containing structurally invalid bytes. Recovery must report `NoManifest` and preserve the caller's existing live journal state.
- This distinguishes an absence of usable manifest candidates from valid manifests whose referenced checkpoint/segment generations cannot be recovered. No local build/test was run; exact-SHA CI is required.


### Distinguish missing manifest candidates from unrecoverable generations (2026-12-23)
- Added a recovery regression where active and previous manifests are both structurally valid, but each references a corrupt checkpoint generation. Recovery must return `NoRecoverableGeneration`, distinct from `NoManifest`, and leave the caller's existing live journal unchanged.
- This verifies that manifest discovery success does not imply a recoverable generation and that failed candidate staging cannot partially replace live state. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject manifest/checkpoint sequence disagreement during recovery (2026-12-23)
- Added a regression with two structurally valid manifests and valid checkpoint/log-segment files, but each manifest's base sequence is inconsistent with its checkpoint's last committed sequence.
- Recovery must reject both candidates as NoRecoverableGeneration and preserve the caller's existing live journal.
- The initial CI exposed a test-fixture scope/brace error; corrected the fixture placement and made the previous segment path local to the test. No local build/test was run; exact-SHA CI is required.

### Distinguish unusable log segments from unusable checkpoints during recovery (2026-12-23)
- Added complementary coverage with both active and previous manifests structurally valid and both referenced checkpoints restored to valid bytes, while both referenced log-segment files are corrupt.
- Recovery must return `NoRecoverableGeneration` and preserve the caller's pre-existing live journal. This isolates segment-generation failure from the existing corrupt-checkpoint case.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fail closed on ambiguous active log-segment reads during recovery (2026-12-23)
- Added a recovery regression where the active manifest and checkpoint are valid, but the active log-segment path is a directory, producing an I/O/ambiguous-read result rather than verifiable corrupt bytes.
- Recovery must return `Indeterminate` instead of silently falling back to the previous generation, and must preserve the caller's existing live journal.
- The fixture restores the active segment after the assertion so subsequent sequence-mismatch coverage remains isolated. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject valid checkpoints whose manifest digest no longer matches (2026-12-23)
- Added recovery coverage that modifies a checkpoint record while preserving a structurally valid checkpoint encoding and generation identity.
- Since the active manifest still commits the original checkpoint digest, recovery must reject the active candidate and recover the previous complete generation.
- The fixture restores the previous log segment before asserting fallback, because an earlier independent case intentionally corrupts both segments; it also restores the original active checkpoint bytes before subsequent sequence-mismatch cases. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject previous checkpoint when its committed digest mismatches (2026-12-23)
- Added recovery coverage where the active checkpoint is corrupt and the previous checkpoint is re-encoded with changed record content while retaining a valid structure and generation identity.
- Since the previous manifest still commits the original checkpoint digest, recovery must return `NoRecoverableGeneration` and preserve the caller's live journal rather than accepting the altered fallback checkpoint.
- The fixture restores both original checkpoint files for subsequent recovery cases. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fail closed on ambiguous active checkpoint reads during recovery (2026-12-23)
- Added a recovery regression where the active checkpoint path is a directory while the previous generation remains available.
- The checkpoint store reports an ambiguous I/O read, so recovery must return `Indeterminate`, not silently fall back to the previous generation, and preserve the caller's existing live journal.
- The fixture restores the original active checkpoint bytes before subsequent cases. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fail closed on ambiguous previous checkpoint reads during recovery (2026-12-23)
- Added coverage where the active checkpoint is verifiably corrupt but the previous checkpoint path is a directory, causing an ambiguous I/O read.
- Recovery must return `Indeterminate`, not report `NoRecoverableGeneration`, and must preserve the caller's existing live journal.
- The fixture restores both checkpoint files before subsequent cases. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fail closed on ambiguous previous log-segment reads during recovery (2026-12-23)
- Added a recovery regression where the active segment is verifiably corrupt but the previous generation's segment path is a directory, producing an ambiguous I/O read.
- Recovery must return `Indeterminate`, not `NoRecoverableGeneration`, and preserve the caller's pre-existing live journal.
- The fixture restores both segment files before subsequent digest-fallback coverage. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fail closed on ambiguous previous manifest reads during recovery (2026-12-23)
- Added coverage where the active manifest and its referenced generation are valid, but the previous manifest path is a directory and therefore cannot be read unambiguously.
- Candidate loading must return an indeterminate recovery result rather than silently ignoring the previous-manifest I/O error; the caller's existing live journal must remain unchanged.
- The fixture restores the original active and previous manifest bytes before the subsequent recovery cases. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Keep manifest candidate enumeration atomic on ambiguous reads (2026-12-23)
- Extended the ambiguous previous-manifest I/O regression to call the manifest store directly with pre-populated output candidates and a nonzero active-candidate count.
- `load_candidates_result` must return `IoError`, clear the partial output vector, and reset the active count to zero rather than exposing a partial candidate set. Recovery is still checked separately for `Indeterminate` and preservation of the live journal.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve checkpoint and segment outputs on ambiguous reads (2026-12-23)
- Added direct store-level regressions that replace a checkpoint or log-segment generation file with a directory, forcing an ambiguous I/O read.
- Both `load_result` APIs must return `IoError` without modifying the caller-provided decoded output; this complements recovery-level fail-closed coverage.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Active manifest candidate enumeration I/O atomicity (2026-12-23)
- Extended the unreadable-active-manifest fixture to exercise `load_candidates_result` directly.
- A directory at the active manifest path must return `IoError`, clear pre-populated candidates, and reset the active candidate count, matching the previous-manifest I/O regression.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Refuse manifest publication on ambiguous active reads (2026-12-23)
- Added a publisher-level regression after seeding active and previous generations, then replacing the active manifest path with a directory to force an I/O/ambiguous read.
- Publishing a newer generation must return `Indeterminate`, leave the unreadable active path untouched, and preserve the previous manifest file rather than treating the active read as verified corruption.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Refuse manifest publication on ambiguous previous reads (2026-12-23)
- Tightened the publisher-level regression by corrupting the active manifest and replacing the previous manifest path with a directory. This forces publication through the fallback-read path and verifies that the previous-manifest I/O error is treated as ambiguous rather than as missing/corrupt data.
- Publishing a newer generation must return `Indeterminate` while preserving the corrupt active bytes and unreadable previous path.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve manifest decode output on checksum failure (2026-12-23)
- Added a codec-level regression that seeds caller-owned manifest output with distinct values, then attempts to decode checksum-corrupted bytes.
- Decode must fail without modifying any output field. This makes the codec's failure atomicity explicit alongside the existing checkpoint/segment store output-preservation guarantees.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve checkpoint and log-segment codec outputs on checksum failure (2026-12-23)
- Added codec-level regressions for both DWHC checkpoints and DWHL log segments. Each test seeds the caller-owned output with a distinct valid value, corrupts the encoded checksum, and verifies decode fails without changing the output.
- The preservation assertion compares canonical re-encodings, covering every serialized field rather than only selected members.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve codec outputs on unsupported versions (2026-12-23)
- Extended failure-atomicity coverage for DWHC checkpoints, DWHL log segments and DWHM manifests beyond checksum errors.
- Each fixture changes the encoded version to an unsupported value and recomputes the relevant checksum, ensuring the decoder reaches version validation rather than failing early on integrity validation.
- Each decode must fail while leaving the caller-owned output unchanged.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Preserve journal record codec output on decode failure (2026-12-23)
- Added record-level codec regressions complementing checkpoint, segment and manifest failure-atomicity coverage.
- A checksum-corrupted record and an unsupported record version with a recomputed checksum must both fail decoding without changing the caller-owned output record.
- The preservation assertion compares canonical encodings, covering every serialized field. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Preserve journal record output on malformed fields (2026-12-23)
- Extended record-codec failure-atomicity coverage to malformed reserved header bytes and out-of-range event values.
- Both fixtures recompute the checksum so decoding reaches structural/semantic validation, then verify the caller-owned output record remains unchanged.
- Preservation is checked through canonical re-encoding of the complete record. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve journal record output on truncated input and invalid magic (2026-12-23)
- Extended record-codec failure-atomicity coverage to exact-size rejection and magic validation.
- A one-byte-truncated record and a wrong-magic record with a recomputed checksum must fail decoding without changing the caller-owned output record.
- The magic fixture recomputes its checksum so the decoder reaches the format-header validation path. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve checkpoint output on malformed header and payload metadata (2026-12-23)
- Extended checkpoint codec failure-atomicity tests to wrong magic, record-count/payload-length mismatch, and non-canonical transfer ordering.
- The malformed magic fixture recomputes its checksum to reach header validation. Each decode must fail while preserving the complete caller-owned checkpoint, verified by canonical re-encoding.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve checkpoint output on invalid generation and embedded records (2026-12-23)
- Extended checkpoint decoder failure-atomicity coverage to a zero generation with a recomputed outer checksum and an embedded journal record with an invalid event plus recomputed inner and outer checksums.
- Both malformed inputs must fail after passing integrity checks while preserving the complete caller-owned checkpoint, verified by canonical re-encoding.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve checkpoint output on semantic record validation failures (2026-12-23)
- Added checkpoint decoder failure-atomicity cases for a last-global-sequence value not reached by the latest records and duplicate embedded record sequences.
- Both fixtures recompute all affected record and checkpoint checksums, ensuring rejection is caused by semantic validation rather than checksum failure.
- The caller-owned checkpoint must remain unchanged after each failed decode. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve checkpoint output on embedded record checksum failure (2026-12-23)
- Added a checkpoint decoder failure-atomicity case where the outer checkpoint checksum is recomputed after corrupting an embedded journal record checksum.
- This ensures the outer envelope passes integrity validation and the embedded record decoder is the failure source; the caller-owned checkpoint must remain unchanged.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve log-segment output on malformed header and embedded records (2026-12-23)
- Extended DWHL segment decoder failure-atomicity coverage to invalid magic with a recomputed header checksum, zero generation with a recomputed header checksum, and an embedded record with an invalid event plus a recomputed record checksum.
- Each malformed image reaches its intended structural or semantic validation path and must leave the complete caller-owned segment unchanged, verified by canonical re-encoding.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve log-segment output on truncated input (2026-12-23)
- Added DWHL decoder failure-atomicity checks for a segment truncated inside its final embedded record and for an incomplete segment header.
- Both malformed inputs must be rejected without modifying the caller-owned segment; canonical re-encoding verifies the original output remains intact.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve log-segment output on invalid sequence metadata (2026-12-23)
- Added DWHL decoder failure-atomicity coverage for an exhausted `UINT64_MAX` base sequence with a recomputed header checksum, and for an embedded record whose sequence is non-contiguous with the segment base while its record checksum remains valid.
- Both cases must fail semantic validation without modifying the caller-owned segment; canonical re-encoding verifies the full output remains unchanged.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject exhausted log-segment record sequence (2026-12-23)
- Added a DWHL decoder test whose base sequence is `UINT64_MAX - 1` and whose embedded record sequence is `UINT64_MAX`, with both header and record checksums recomputed so validation reaches the sequence boundary.
- The decoder must reject the exhausted sequence and leave the caller-owned output unchanged, verified by canonical re-encoding.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve log-segment output on header checksum failure (2026-12-23)
- Added a DWHL codec regression that corrupts the stored header checksum while leaving the header fields and embedded records intact.
- Decode must reject the damaged header and preserve the complete caller-owned segment, verified by canonical re-encoding. This distinguishes header-integrity failure from the existing embedded-record checksum failure case.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve log-segment output on embedded record checksum failure (2026-12-23)
- Added a DWHL decoder failure-atomicity case that corrupts the checksum of an embedded journal record while leaving the segment header intact.
- Decode must reject the segment and preserve the complete caller-owned output, verified by canonical re-encoding. This isolates embedded-record integrity failure from the segment-header checksum path.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Verify valid empty log-segment suffix (2026-12-23)
- Added a positive DWHL codec regression for an empty suffix: a checkpoint may already cover the complete journal, so a segment with a valid generation/base sequence and zero records must encode and decode successfully.
- The test verifies the decoded generation and base sequence and confirms that the resulting record list is empty. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject trailing non-record bytes in log segments (2026-12-23)
- Added a DWHL decoder failure-atomicity case by appending a single trailing byte to an otherwise valid empty segment image.
- Decode must reject the non-record-aligned payload and preserve the caller-owned segment, verified by canonical re-encoding. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Preserve multiple transfer states through empty-suffix recovery (2026-12-23)
- Extended the durable generation publisher/recovery integration test so its checkpoint contains two independent transfers: one in `Begun` state and one terminal `Aborted` state.
- The published log segment remains empty; recovery must preserve both latest transfer records, report two transfers, advance the next sequence from the checkpoint boundary, and remain out of recovery-required state.
- This exercises checkpoint state retention beyond a single in-progress transfer. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Replay suffix for one of multiple checkpointed transfers (2026-12-23)
- Added recovery coverage where a checkpoint contains two transfer identities and the durable suffix advances only the second transfer from `Begun` to `SnapshotStaged`.
- The test verifies contiguous sequence advancement, unchanged state for the first transfer, updated milestone state for the second, and retention of both identities.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fix multi-transfer checkpoint fixture ordering (2026-12-23)
- Corrected the new `recover_from_checkpoint` regression fixture to provide its `latest_records` in canonical ascending `transfer_id` order, as required by checkpoint validation.
- The checkpoint codec sorts a copy when encoding, but direct recovery validates the supplied checkpoint in place; the test had supplied the same records in reverse order and therefore exercised invalid-checkpoint rejection rather than suffix replay.
- No production behavior changed. Exact-SHA CI is required; no PR/merge; `master` remains untouched.


### Fix duplicate-checkpoint negative test mutations after canonical ordering (2026-12-23)
- Corrected the duplicate-identity and duplicate-sequence codec fixtures to mutate the second canonical checkpoint record, rather than the first record with its already-existing transfer ID/sequence.
- The prior ordering fix made the old negative-test mutations no-ops; the codec was not at fault. Both invalid fixtures now create genuine duplicates again.
- No production behavior changed. Exact-SHA CI is required; no PR/merge; `master` remains untouched.


### Replay interleaved suffix records across checkpointed transfers (2026-12-23)
- Added a recovery regression where two contiguous suffix records advance different transfer identities from the same checkpoint: transfer 9002 is staged at sequence 3, then transfer 9001 at sequence 4.
- The test verifies both updated states and snapshot sequence values, transfer count preservation, and next global sequence 5 after replay.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Replay successive milestones for one checkpointed transfer (2026-12-23)
- Added recovery coverage for a three-record contiguous suffix advancing transfer 9002 through SnapshotStaged, SourceFreezeIntent, and SourceFrozen while transfer 9001 remains unchanged.
- The test verifies the final milestone, immutable snapshot sequence, both retained transfer identities, and next global sequence 6.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Replay final-delta seal and authority commit milestones (2026-12-23)
- Added checkpoint-suffix recovery coverage advancing a second transfer from its checkpointed `Begun` state through `SnapshotStaged`, `SourceFreezeIntent`, `SourceFrozen`, `FinalDeltaSealed`, `AuthorityCommitIntent`, and `AuthorityCommitted`.
- The test verifies the final delta sequence remains present at recovery, the snapshot sequence is retained, the unrelated transfer remains `Begun`, and the global next sequence advances contiguously to 9.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fix committed suffix recovery fixture sequence continuity (2026-12-23)
- Corrected the final-delta/authority-commit recovery test fixture to include the preceding SnapshotStaged, SourceFreezeIntent, and SourceFrozen suffix records (sequences 3–5) before FinalDeltaSealed and the authority-commit milestones (sequences 6–8).
- The prior fixture began at sequence 6 even though its checkpoint base was 2, so recovery correctly rejected the non-contiguous suffix before reaching the intended assertions.
- No production behavior changed. Exact-SHA CI is required; no PR/merge; `master` remains untouched.


### Replay authority activation milestones from checkpoint suffix (2026-12-23)
- Extended the contiguous checkpoint-suffix recovery regression beyond AuthorityCommitted through ActivationIntent and Activated.
- The test verifies both activation records decode and replay, the transfer reaches terminal Activated, snapshot sequence 40 and final-delta sequence 44 remain intact, the unrelated checkpointed transfer remains Begun, and next global sequence advances to 11.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Reject final-delta mutation during checkpoint suffix recovery (2026-12-23)
- Added a recovery regression with a checkpointed AuthorityCommitted transfer carrying snapshot sequence 40 and final-delta sequence 44.
- The suffix uses the legal next event ActivationIntent but changes final-delta sequence to 45; recovery must reject the semantic mutation and expose no partial transfer state.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Reject recovery suffixes after every terminal transfer state (2026-12-23)
- Extended checkpoint-suffix recovery regression coverage to the remaining terminal states, Aborted and ReconciliationRequired, complementing the existing Activated case.
- Each fixture attempts a later SnapshotStaged event for the same transfer; recovery must fail closed, retain recovery_required, and expose no partial transfer state.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Preserve immutable identity in aborted checkpoint tombstones (2026-12-23)
- Added a suffix-recovery regression proving that an Aborted transfer ID remains reserved to its original region after checkpointing.
- A contiguous SnapshotStaged suffix that reuses the ID with a different region must fail with TransferIdentityConflict, leave recovery required, and expose no partial state.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Preserve all transfer identity fields in aborted checkpoint tombstones (2026-12-23)
- Extended checkpoint-suffix recovery coverage beyond region identity to source server, target server, and source epoch.
- Reusing an aborted transfer ID while changing any one of these immutable identity fields must report TransferIdentityConflict and expose no partial recovered state.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject conflicting transfer identities inside a checkpoint (2026-12-23)
- Added direct recovery coverage for a structurally conflicting checkpoint whose two latest records reuse one transfer ID with different region identity.
- Recovery must classify the checkpoint as InvalidCheckpoint before reading the suffix store, remain recovery-required, and expose no partial transfer state.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Correct conflicting checkpoint identity fixture (2026-12-23)
- Fixed the negative recovery fixture so both checkpoint records actually reuse the same transfer ID while differing in region identity. The previous fixture changed only the region of a distinct transfer ID, which is a valid independent transfer and therefore correctly passed validation.
- The corrected checkpoint must be rejected as InvalidCheckpoint before suffix storage is read; no production code changed.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Reject duplicate same-identity checkpoint entries during recovery (2026-12-23)
- Added a direct `recover_from_checkpoint` regression for two latest-record entries with the same transfer ID and identical immutable identity, but distinct record sequences.
- Recovery must classify the duplicate checkpoint representation as InvalidCheckpoint before reading the suffix store and expose no partial state. This complements the conflicting-identity checkpoint case.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Recover durable abort-intent completion (2026-12-23)
- Added an end-to-end journal regression for a transfer that stages a snapshot, persists AbortIntent, then persists terminal Aborted.
- A fresh journal instance must recover the terminal tombstone, retain the staged snapshot sequence, restore the next global sequence, and clear the recovery-required flag.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Preserve interrupted abort intent for reconciliation (2026-12-23)
- Added a crash-boundary regression where the durable journal ends at AbortIntent, before source release and terminal Aborted.
- Recovery must expose AbortIntent as the latest milestone, preserve the staged snapshot sequence, restore the next sequence, and avoid falsely reporting a completed abort. Host reconciliation remains responsible for resolving the pending operation.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Replay terminal resolutions of checkpointed abort intents (2026-12-23)
- Added a checkpoint-suffix recovery regression with two independent transfers at the durable `AbortIntent` milestone.
- The contiguous suffix resolves one transfer to terminal `Aborted` and the other to `ReconciliationRequired`; recovery must preserve each snapshot sequence, both transfer identities, and the next global sequence without entering recovery-required state.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Preserve immutable identity while resolving checkpointed abort intents (2026-12-23)
- Added suffix-recovery regressions for a checkpointed `AbortIntent` followed by its terminal `Aborted` record.
- Attempts to change region, source server, target server, or source epoch during that resolution must fail with `TransferIdentityConflict`, keep recovery required, and expose no partial state.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Clear prior journal state when checkpoint suffix reads fail (2026-12-24)
- Added a recovery regression that first seeds a journal instance with a successfully recovered transfer, then forces the checkpoint suffix store read to fail.
- The failed checkpoint recovery must report `StoreReadFailed`, retain `recovery_required`, reset the next sequence, and expose no transfer from the previous successful recovery.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Atomic checkpoint suffix replay failure (2026-12-24)
- Added a direct recovery regression with a valid first suffix milestone followed by an invalid transition.
- Recovery must not expose either checkpoint state or the valid suffix prefix; it remains recovery-required, resets the next sequence, and reports the failing suffix record index and sequence.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Diagnose corrupt checkpoint suffix after a valid prefix (2026-12-24)
- Added a checkpoint-recovery regression with one valid suffix milestone followed by a truncated/corrupt record.
- Recovery must report `CorruptRecord`, identify the second suffix entry, leave the untrusted sequence diagnostic at zero, and expose neither checkpoint state nor the valid suffix prefix.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Diagnose sequence gap after a valid checkpoint suffix prefix (2026-12-24)
- Added a checkpoint-recovery regression with a valid SnapshotStaged suffix record followed by a legal next milestone carrying a skipped global sequence.
- The checkpoint ends at global sequence 2; the valid SnapshotStaged record uses sequence 3, while the later SourceFreezeIntent deliberately uses sequence 5 (missing sequence 4).
- Added a boundary regression proving a suffix record at UINT64_MAX is rejected as SequenceDiscontinuity: accepting it would make the next global sequence unrepresentable. The last recoverable checkpoint base remains UINT64_MAX - 1 with an empty suffix.
- Recovery must report `SequenceDiscontinuity`, identify the second record and its decoded sequence, and expose no checkpoint or suffix-prefix state.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Validate authority keyset pages before route reconciliation (2026-12-24)
- Hardened `RegionMigrationCoordinator::reconcile_page` against malformed authority-store pagination responses.
- Rejects zero/oversized limits, oversized pages, empty pages claiming more data, non-increasing region keys, zero owners/epochs, and a cursor that does not match the final returned key.
- Validates the entire page before applying any lease, preventing infinite bootstrap loops, skipped keys, and partial route updates from a malformed page.
- Added regression coverage for out-of-order keys, cursor mismatch, empty-more pages, and invalid lease identity; each failure must leave the local directory unchanged.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Document and test authority pagination convergence (2026-12-24)
- Clarified that bootstrap Ready only completes the current non-snapshot keyset scan; a lease changed after its page was read can leave an earlier route stale.
- Documented the host responsibility to run a fresh full reconciliation pass after the authority store quiesces (or use a store-specific convergence mechanism).
- Added regressions that change an already-scanned lease and insert a new lease behind the active keyset cursor while later pages are still being read. The first pass can retain the stale route and miss the insertion; a fresh full pass after quiescence converges the changed owner/epoch and discovers the inserted lease. The regression explicitly advances all three one-record pages introduced by the lower-key insertion.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Retry failed region-routing bootstrap after authority repair (2026-12-24)
- Added a regression proving that a failed bootstrap pass can be restarted after its missing authority owner is registered.
- The retry must reset the cursor, failure state, counters, and bounded rejection samples; a fresh pass must then reconcile the previously rejected lease and reach Ready.
- No production behavior changed. Exact-SHA CI is required; no PR/merge; `master` remains untouched.


### Isolate failed-admission bootstrap fixture (2026-12-24)
- Fixed a test-order dependency introduced when the rejected-owner bootstrap test repaired its authority directory and retried successfully.
- The later admission-gate failure test now owns a separate authority store and directory with an unresolved owner, so it continues to exercise the fail-closed state independently of the repaired fixture.
- No production behavior changed. Exact-SHA CI is required; no PR/merge; `master` remains untouched.


### Close region admission throughout authority rescan (2026-12-24)
- Extended the admission-gate regression to run a second bounded authority reconciliation after the gate has already reached Ready.
- The test verifies that calling bootstrap start() immediately closes admission, that the gate stays closed between one-record pages, and that serving resumes only after the complete successful rescan.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject invalid server availability values (2026-12-24)
- Hardened `WorldRegionDirectory::set_server_availability` to accept only the three declared states: Online, Draining, and Offline.
- Added a regression proving an out-of-range enum value is rejected without changing the server's existing Online state. This prevents invalid caller input from being interpreted inconsistently by admission and migration checks.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Validate region authority update wire boundaries (2026-12-24)
- Added focused DWLU codec coverage to the existing client-dispatcher integration test: exact wire size and magic, valid round-trip, unsupported version, wrong magic, zero region/epoch, truncated input, and trailing bytes.
- Every malformed decode case verifies failure atomicity: the caller-owned output remains unchanged. This covers the trusted ownership-epoch control message independently of the UDP handoff flow.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject authority epoch rollback in the region client receiver (2026-12-24)
- `RegionReplicationClientReceiver::update_authority` now rejects a lower ownership epoch for its current region before resetting the underlying replication receiver.
- The transport integration test verifies a stale update leaves the current epoch, initialized state, and applied sequence unchanged, then confirms a newer epoch still resets the sequence baseline.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Keep region replication receivers bound to their construction region (2026-12-24)
- Tightened `RegionReplicationClientReceiver::update_authority`: a receiver is permanently scoped to its constructor-supplied region and now rejects updates for any other region, even when the supplied epoch is newer.
- Epoch updates for the same region remain monotonic; stale epochs are rejected and a newer epoch resets the replication baseline.
- Extended the UDP transport integration test to verify a cross-region update leaves region identity, epoch, initialization, and applied sequence unchanged.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Validate replication control kind in the ACK tracker API (2026-12-24)
- `ReplicationAckTracker::acknowledge` now accepts only `Acknowledgement` messages, and `request_resync` only accepts `ResyncRequest` messages.
- This enforces the control-message contract at the public tracker boundary rather than relying solely on `process_replication_control` to route kinds correctly.
- Added regressions for both mismatched kinds and verified rejected inputs leave acknowledgement and snapshot-required state unchanged.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Verify region-scoped ownership epochs across client region moves (2026-12-24)
- Added a regression proving replication delivery scopes can move from one region to another even when the destination region's ownership epoch is numerically lower; epochs are scoped to a region, not globally ordered across regions.
- The test verifies migration resets ACK/snapshot state, rejects delayed ACKs from the previous region, and accepts the destination region's fresh snapshot ACK.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Make replication client scope rebinding preflight-safe (2026-12-24)
- Added `ReplicationAckTracker::can_set_scope` to validate a requested region/epoch transition without mutating delivery state.
- `ReplicationSessionCoordinator::set_client_scope` now preflights both the tracker transition and the ReplicationManager client before changing the tracker epoch or clearing pending batches. A missing replication client can no longer leave the ACK tracker advanced to an epoch that was not actually rebound.
- Added unit coverage that a stale-epoch preflight rejects without changing the current scope.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


- ReplicationAckTracker's internal sequence-only resync helper now inherits the client's current region and ownership epoch. This keeps timeout-driven recovery valid for region-scoped clients; regression coverage verifies stale-epoch rejection and scoped internal resync acceptance.


### Use the supplied clock consistently for replication ACK deadlines (2026-12-24)
- `ReplicationSessionCoordinator` now carries the caller-supplied `Clock::time_point` through snapshot/delta sends, pending flushes, control-message resync, and timeout recovery. `last_send_` no longer silently switches back to wall-clock `Clock::now()` during a deterministic or externally driven tick.
- Added an integration regression that polls twice with the same future clock value and verifies the newly sent recovery snapshot is not immediately timed out a second time.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Request replication resync after fragment assembly timeout (2026-12-24)
- `ReplicationClientReceiver` now detects when its chunk assembler expires an incomplete logical batch, both during explicit `expire(now)` calls and before processing a subsequent WorldSync message.
- Expiration sets the receiver's resync flag so the caller can send a `ResyncRequest` instead of silently remaining stuck after buffered fragments are discarded.
- Added deterministic coverage proving an incomplete initial snapshot expires, releases buffered state, and exposes a sequence-1 resync request.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Request replication resync after invalidated fragment batches (2026-12-24)
- `ReplicationClientReceiver` now detects when `ReplicationChunkAssembler::accept` removes an existing pending batch because of a conflicting duplicate, inconsistent chunk metadata, or a buffer-capacity rejection. It raises a resync request instead of silently losing the partial batch.
- Added a receiver regression for a structurally valid conflicting duplicate: the assembler drops the incomplete snapshot and the receiver emits a sequence-1 resync request.
- Updated the world-replication architecture note to document recovery after both timeout and invalidation. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Make replication resync requests idempotent while a snapshot is in flight (2026-12-24)
- ReplicationSessionCoordinator::handle_message no longer replaces an already-sent replacement Snapshot when the same Resync request is delivered again before its application ACK.
- A partially admitted pending Snapshot is retried as the same logical batch; a fully sent Snapshot is left in flight. Added ReplicationAckTracker::snapshot_in_flight to distinguish that state from an unacknowledged Delta.
- Added unit coverage for snapshot-in-flight tracking and UDP integration coverage proving a duplicate Resync does not allocate or deliver another replacement Snapshot.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Preserve snapshot recovery across delayed duplicate ACKs (2026-12-24)
- Added a tracker regression for an ACK of the previously acknowledged Delta arriving after a replacement Snapshot has been sent but before that Snapshot is applied.
- The duplicate ACK remains idempotently acceptable, but must not advance the ACK baseline or clear the replacement snapshot requirement; only the replacement Snapshot's own sequence releases replication.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Resolve concurrent identical snapshot publication races (2026-12-24)
- FileRegionStateSnapshotStore now retries reading a destination observed during a concurrent publish, including after POSIX no-replace link returns EEXIST.
- A readable identical record returns Durable; a readable conflicting record returns NotWritten; a record that remains unreadable after the bounded retry is Indeterminate rather than incorrectly reporting a definite non-write.
- Corrected the concurrency test's diagnostic newline literal so status output is not polluted by a multi-character constant.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Reject special-file snapshot records without blocking (2026-12-24)
- Added POSIX FIFO coverage for the durable region snapshot store.
- Reads must reject FIFO entries promptly; writes must report an indeterminate outcome rather than adopting a non-regular path; diagnostic inventory must classify the FIFO as Other/non-regular.
- This locks in the existing no-follow/nonblocking file-open behavior and guards against regressions that could hang startup or recovery.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Reject FIFO objects in the append-only handoff journal (2026-12-24)
- Extended the POSIX special-file regression suite to cover the append-only FileRegionHandoffJournalStore, in addition to checkpoint, segment, and manifest stores.
- With the coordination lock held, append must reject a FIFO as NotWritten; journal recovery reads must reject it as unreadable. Both paths use nonblocking open plus handle-type validation.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Make snapshot inventory metadata inspection no-follow and atomic (2026-12-24)
- Replaced separate symlink-status and path-based file-size queries with one no-follow metadata observation per directory entry.
- POSIX uses lstat; Windows opens the reparse point itself and validates the handle attributes/type before accepting regular-file size.
- This avoids a status-to-size symlink replacement race causing inventory to report metadata from an unrelated target.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Request explicit Windows metadata access for snapshot inventory (2026-12-24)
- Snapshot inventory opens each entry with `FILE_FLAG_OPEN_REPARSE_POINT` to inspect the link itself; request `FILE_READ_ATTRIBUTES` explicitly so `GetFileInformationByHandle` has the documented access right on Windows.
- Keeps metadata inspection no-follow while avoiding access-denied failures from a zero-access handle.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Cover POSIX checkpoint and segment symlink rejection (2026-12-24)
- Added POSIX regression coverage proving checkpoint and log-segment readers reject symlink generation paths rather than following them to regular target files.
- This complements the existing Windows reparse-point tests and POSIX FIFO nonblocking tests; no production behavior changed.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject checkpoint and segment publication through POSIX symlinks (2026-12-24)
- Extended the POSIX checkpoint/segment symlink regression beyond reads: publishing a generation whose destination is a symlink must return Indeterminate and must not modify the regular target.
- The test holds the journal-wide coordination lock and checks the target bytes after both rejected publication attempts.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject non-regular coordination lock files (2026-12-24)
- Extended the POSIX FIFO regression to cover immutable checkpoint, log-segment, and manifest publication as well as reads; publication must return `Indeterminate` without blocking or replacing the FIFO.
- Added a POSIX regression proving the journal coordination lock constructor rejects a dedicated FIFO path without blocking. The fixture uses a separate path from the regular journal lock file created by the surrounding test.
- The lock opener already uses nonblocking/no-follow flags and validates the opened descriptor as a regular file; this closes test coverage for special-file input.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject symlinked storage directories (2026-12-24)
- Snapshot, checkpoint, log-segment, and manifest store constructors now inspect the final directory component with `symlink_status` after directory creation and reject it unless it is an actual directory (not a symlink).
- Added POSIX regression coverage for all four store constructors using a directory symlink fixture.
- This protects the configured store directory itself; it does not claim to eliminate races involving replacement of ancestor directories.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fix POSIX storage-directory symlink test include (2026-12-24)
- CI #1544 failed on Linux because the new directory-symlink regression instantiated `RegionStateTransferFileStore` without including its declaration in `RegionHandoffJournalTests.cpp`.
- Added the missing `RegionStateTransferFileStore.h` include; the Windows build had passed because that POSIX-only test block is excluded there.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Correct snapshot store type in directory symlink regression (2026-12-24)
- CI #1545 confirmed the added header was valid, but the test still used a nonexistent type name. The implementation is `FileRegionStateSnapshotStore`, not `RegionStateTransferFileStore`.
- Corrected the POSIX regression fixture to instantiate the actual snapshot-store class.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Cover Windows storage-directory reparse-point rejection (2026-12-24)
- Added Windows regression coverage for all four file-backed stores (snapshot, checkpoint, log-segment, manifest): their configured final directory component must be rejected when it is a directory symbolic link/reparse point.
- This complements the existing POSIX directory-symlink constructor test; ancestor-directory trust and TOCTOU hardening remain separate concerns.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Cover Windows snapshot-file reparse rejection (2026-12-24)
- Extended the Windows reparse-point regression fixture to include the snapshot store, verifying that a snapshot filename implemented as a symbolic link to a regular file is rejected by `read()`.
- This closes the Windows file-level coverage gap alongside the existing checkpoint, log-segment, and manifest checks.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Pin manifest store operations to directory handle (2026-12-25)
- POSIX manifest-store construction now opens and retains a no-follow directory descriptor after validating the configured directory tree.
- Manifest reads use openat against the pinned descriptor with O_NOFOLLOW and O_NONBLOCK and validate the opened object as a regular 64-byte file; temporary creation, cleanup, replacement, and directory durability use openat, unlinkat, renameat, and fsync on that same descriptor.
- Added a POSIX regression that renames the configured manifest directory and creates a replacement at the original path; publish and recovery must continue using the originally opened directory.
- Windows remains path-based and requires separate handle-relative hardening. This narrows POSIX pathname-replacement exposure but does not claim all hostile concurrent filesystem races are eliminated.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Pin log segment store operations to directory handle (2026-12-25)
- POSIX log-segment store construction now opens and retains a no-follow directory descriptor after validating the configured directory tree.
- Immutable segment reads use openat with O_NOFOLLOW and O_NONBLOCK, then fstat the opened descriptor and enforce the configured byte limit. Temporary creation, hard-link publication, cleanup, and directory fsync use openat, linkat, unlinkat, and the pinned descriptor.
- Added a POSIX regression that renames the configured segment directory and creates a replacement at its original path; publish and load remain bound to the original directory.
- Windows operations remain path-based; this change does not claim that every hostile concurrent filesystem race is eliminated.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Pin coordination lock access to its parent directory (2026-12-25)
- POSIX coordination-lock construction now opens and retains the parent directory through the no-follow directory traversal helper, then creates/opens the lock file with openat and O_NOFOLLOW relative to that pinned descriptor.
- The lock remains bound to the originally opened parent if its pathname is renamed and replaced. A POSIX regression verifies that the pinned lock and a lock opened through the replacement path are independent and can both be acquired.
- Windows continues to use its existing CreateFileW handle validation; this change does not claim full Windows handle-relative hardening or eliminate all hostile filesystem races.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Pin POSIX region snapshot store operations to directory handle (2026-12-25)
- Snapshot-store construction now pins the validated directory with the no-follow directory traversal helper.
- POSIX snapshot reads, temporary creation, no-replace publication, cleanup, directory durability, and startup inventory are all relative to that retained descriptor (openat, linkat, unlinkat, fstatat, and fdopendir). Renaming and replacing the configured pathname no longer redirects operations or inventory to the replacement directory.
- Added a POSIX regression covering read, write, and inventory after pathname replacement. Windows remains path-based and still needs separate handle-relative hardening; this does not claim all hostile concurrent filesystem races are eliminated.
- Startup inventory also checks the pinned directory's link count: an unlinked directory descriptor must report `Unreadable`, not be misclassified as a healthy empty store.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Cover Windows storage ancestor reparse points (2026-12-25)
- Added Windows regression coverage for all six file-backed storage components: snapshot, checkpoint, log-segment, manifest, append-only journal, and coordination lock constructors reject a directory reparse point in an ancestor path component.
- Added the link/.. traversal case to ensure lexical parent traversal does not hide a reparse point before validation.
- This verifies constructor-time path validation; Windows operations remain path-based and still require separate handle-relative hardening.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Preserve safe POSIX parent traversal in no-follow directory walker (2026-12-25)
- Added a positive regression alongside the ancestor-symlink rejection case: a real child directory followed by `..` must still be accepted by `open_directory_without_symlinks` and resolve to the original parent directory (verified by device/inode).
- This guards against a future overcorrection that rejects every parent component instead of rejecting symlinks before traversal.
- Test/documentation-only. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Cover valid Windows parent traversal in store paths (2026-12-25)
- Added a Windows regression proving a snapshot store can be constructed through a real `child/..` path while the adjacent ancestor-reparse test still rejects `link/..`.
- This distinguishes safe parent traversal from traversal through a reparse point on Windows.
- Test/documentation-only. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Extend valid Windows parent traversal coverage to all stores (2026-12-25)
- Expanded the positive `child/..` path regression from the snapshot store to all six Windows file-backed stores: snapshot, checkpoint, log segment, manifest, journal, and coordination lock.
- This verifies consistent constructor behavior across every store while the adjacent ancestor-reparse test continues to reject `link/..`.
- Test/documentation-only. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Cover Windows ancestor reparse traversal across all stores (2026-12-25)
- Expanded the negative `link/..` regression to all six Windows file-backed stores: snapshot, checkpoint, log segment, manifest, append-only journal, and coordination lock.
- Each constructor now has an independent assertion, so a regression in one store cannot be masked by another store's rejection.
- This verifies constructor-time path validation only; Windows operations remain path-based and still require separate handle-relative hardening.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Reject operations on an unlinked POSIX checkpoint directory (2026-12-25)
- Checkpoint publication and loading now validate the pinned directory descriptor and return an I/O failure when its directory has been unlinked.
- Added a POSIX regression that holds the journal coordination lock outside the store directory, unlinks the directory, and verifies both operations are rejected.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Reject operations on an unlinked POSIX journal parent (2026-12-25)
- The append-only journal now checks its pinned parent descriptor before reads and appends and refuses operations if the directory has been unlinked.
- This prevents a write into an unreachable directory from being reported as durable and prevents recovery from misreporting an unlinked journal as an empty history.
- Added a POSIX regression that acquires the required coordination lock, removes the empty directory after store construction, and verifies append/read rejection.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject coordination locks whose pinned parent directory is unlinked (2026-12-25)
- POSIX coordination-lock ownership now requires the retained parent directory descriptor to still identify a linked directory. Both blocking and nonblocking acquisition return an I/O error after the parent is unlinked, and `owns_lock()` no longer reports a detached lock as valid.
- Added a regression that unlinks the open lock file and its parent directory, then verifies ownership and both acquisition APIs reject the detached location.
- Windows behavior is unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject manifest operations on an unlinked POSIX directory (2026-12-25)
- Manifest publication and candidate recovery now validate the pinned directory descriptor and report I/O failure when its directory has been unlinked.
- Added a POSIX regression with the coordination lock held outside the removed store directory; publication is rejected and candidate output/count are reset on failed recovery.
- Windows behavior is unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject operations on an unlinked POSIX log-segment directory (2026-12-25)
- Log-segment publication and loading now validate the pinned directory descriptor and report I/O failure if the directory has been unlinked.
- Added a POSIX regression with the journal coordination lock held outside the removed store directory; publication is rejected and failed loading leaves caller output unchanged.
- Windows behavior is unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Reject snapshot operations in unlinked POSIX directories (2026-12-25)
- Snapshot writes and reads now validate the pinned directory descriptor; writes return NotWritten and reads fail when the directory has been unlinked.
- Added a POSIX regression covering write, read and startup inspection against a detached directory.
- Existing inventory behavior remains Unreadable for an unlinked directory. Windows behavior is unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Open secret files without following POSIX symlinks (2026-12-25)
- POSIX secret loading now opens with O_NOFOLLOW and validates regular-file type and restrictive permissions using fstat on the opened descriptor, removing the stat/open race.
- Reads only the first line with a fixed size bound; Windows loading behavior is unchanged.
- Added a POSIX regression proving an owner-only target cannot be loaded through a symlink. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Bound POSIX secret-file line length (2026-12-25)
- Added a regression proving the POSIX secret loader rejects a first line larger than its 16 KiB input bound instead of allocating without limit.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Correct oversized secret test newline fixture (2026-12-25)
- Corrected the oversized-line regression fixture to contain an actual newline after the oversized first line, rather than a literal backslash-n sequence.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Bound and reject reparse-point secret files on Windows (2026-12-25)
- Windows secret loading now opens the path through its native filesystem path with CreateFileW and FILE_FLAG_OPEN_REPARSE_POINT, then validates the opened handle as a disk-backed, non-directory, non-reparse file.
- The first-line reader now applies the same 16 KiB bound and bounded 512-byte reads on Windows as on POSIX; failed reads and close errors zero the buffered line before returning.
- Added cross-platform oversized-first-line coverage and a Windows file-symlink regression. Windows ACL inspection remains out of scope; NTFS permissions must still restrict access.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Remove duplicate platform-specific oversized secret fixture (2026-12-25)
- The shared 16 KiB first-line regression also covered POSIX, so its earlier POSIX-only duplicate declaration was removed after CI exposed a same-scope redeclaration error.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Zeroize secret-file read scratch buffer (2026-12-25)
- The bounded secret-file reader now securely clears its fixed 512-byte stack buffer after the read/close phase on both POSIX and Windows, including over-limit and read-error paths, before parsing or returning.
- This complements zeroization of the accumulated line and parser temporaries; it does not change file validation or parsing behavior.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Clear stale secret-file diagnostics on entry (2026-12-25)
- `load_secret_file` now clears the caller-provided error string before attempting I/O, matching `secret_from_environment` and ensuring a successful load cannot leave an earlier failure message behind.
- Added a regression that performs a successful load immediately after a rejected short secret and verifies the diagnostic is empty.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

### Reject embedded NUL bytes in secret-file paths (2026-12-25)
- `load_secret_file` now rejects `std::string` paths containing an embedded NUL before passing them to OS path APIs, which would otherwise silently truncate the path and potentially open a different file than the caller specified.
- Added a cross-platform regression using a valid secret-file path with an appended NUL and suffix; the loader must reject it rather than load the truncated prefix.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Reject FIFO secret-file inputs without blocking (2026-12-25)
- Added POSIX regression coverage that creates a FIFO at the configured secret-file path and verifies the loader rejects it as non-regular.
- The test exercises the existing nonblocking open plus descriptor-type validation, guarding against a server startup hang when a secret path is accidentally configured as a pipe.
- No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject embedded NUL bytes in secret contents (2026-12-25)
- Secret parsing now rejects embedded NUL bytes after trimming and before calling the C-string-based hexadecimal parser. This prevents a binary file line from being silently truncated at NUL and accepted as a valid shorter secret.
- The original input and trimmed copy are securely zeroized on this rejection path, and a regression verifies valid hexadecimal text followed by NUL and a suffix is rejected.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Avoid uncleared hexadecimal parser copies for loaded secrets (2026-12-25)
- The secret-file/environment parser no longer calls the generic C-string `parse_hex` helper, which made an additional internal string copy that was not zeroized.
- Secret hex decoding is now performed directly from the trimmed buffer; malformed partial output is securely cleared, and the trimmed input is cleared before returning. Existing length, hex syntax, and embedded-NUL checks are preserved.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject impossible secret minimum lengths (2026-12-25)
- Secret parsing now rejects requested minimum lengths above the 4096-byte maximum before constructing the usual diagnostic. This avoids overflow in the byte-to-hex-digit diagnostic calculation for extreme `size_t` values.
- Added file and environment regressions using `std::numeric_limits<std::size_t>::max()`; both require a clear maximum-length error.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Correct the impossible environment-secret test setup (2026-12-25)
- The first regression attempted to parse an unset environment variable, which correctly returns `nullopt` without error and therefore never reaches secret-length validation.
- Moved the extreme-minimum assertion after setting a valid environment secret, so it exercises the intended parser validation rather than the documented unset-variable behavior.
- Exact-SHA CI for the initial test exposed this fixture mistake on Linux, Windows and ASan; no production defect was indicated.


### Reject symlinked parent directories for POSIX secret files (2026-12-25)
- POSIX secret-file loading now walks and pins the parent directory path one component at a time with openat, O_DIRECTORY, and O_NOFOLLOW, then opens the final filename relative to that descriptor. A symlink in any parent component can no longer redirect secret loading.
- Added a regression proving that an otherwise valid owner-only secret cannot be loaded through a symlinked parent directory. Final-component symlink rejection remains enforced on the opened file descriptor.
- Windows secret-file loading remains based on its existing CreateFileW reparse-point validation; this change does not claim Windows handle-relative traversal or eliminate all pathname races there.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Validate environment-secret variable names (2026-12-25)
- `secret_from_environment` now rejects a null or empty variable name before calling `std::getenv`, returning `nullopt` with a clear error instead of invoking the C runtime with an invalid argument.
- Added regression coverage for both null and empty names and updated the public API comment. An unset, valid variable name remains a non-error `nullopt`.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Correct empty environment-variable name check (2026-12-25)
- CI #1594 exposed that the empty-name guard compared against a multi-character escaped literal (`'\\0'`) instead of the NUL character (`'\0'`). As a result, the empty string was not rejected on Windows or Linux.
- Corrected the comparison to use the actual NUL character literal. The existing null-name and empty-name regressions now exercise the intended contract.
- The failing exact-SHA CI was caused by this production-code typo; no test was weakened or removed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject invalid environment variable names containing equals (2026-12-25)
- `secret_from_environment` now rejects names containing `=` before calling the C runtime. Such names cannot identify a valid environment entry and may trigger platform-specific invalid-parameter behavior.
- Added a regression proving an equals-containing name is rejected with a diagnostic; null/empty-name checks and the unset-valid-name behavior remain intact.
- Updated the public API comment. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject Windows reparse-point parent paths for secret files (2026-12-25)
- Windows secret loading now checks each parent-directory component with GetFileAttributesW and rejects reparse points before opening the final file. The final file remains independently opened with FILE_FLAG_OPEN_REPARSE_POINT and validated through its handle.
- Added a Windows regression proving a valid secret cannot be loaded through a directory symlink/reparse point.
- This improves fail-closed path validation but does not provide handle-relative traversal; hostile concurrent replacement of a parent component can still create a pathname TOCTOU race.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Validate Windows secret parent directories through handles (2026-12-25)
- Parent-directory validation now opens each component with FILE_FLAG_OPEN_REPARSE_POINT and FILE_FLAG_BACKUP_SEMANTICS, then inspects FileAttributeTagInfo on that handle. This avoids relying on a separate GetFileAttributesW pathname query for the component being inspected.
- Reparse points and non-directory components are rejected based on the opened handle. The final secret file is still opened and validated separately.
- This does not close the race between parent validation and the later final-path open; handle-relative traversal remains outstanding.
- No local build/test was run; exact-SHA CI is required.


### Reject Windows secret paths with a reparse-point ancestor (2026-12-25)
- Extended secret-file regression coverage so the immediate parent is a real directory while an ancestor component is a directory reparse point.
- This exercises the full parent-component walk rather than only a reparse point used as the direct parent. It is test-only and does not close the pathname TOCTOU gap between validation and final-file open.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Validate the Windows secret-path root handle (2026-12-25)
- The Windows secret-file parent walk now validates the opened filesystem root handle as disk-backed, directory, and non-reparse before using it as the traversal anchor.
- This makes root validation consistent with the checks already applied to subsequent parent components and fails closed if the root handle does not identify an ordinary directory.
- Parent handles remain held until the final path-based file open, reducing but not eliminating pathname TOCTOU exposure; this is not full handle-relative traversal.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Accept Windows secret files beneath ordinary nested parents (2026-12-26)
- Added a positive Windows regression proving the secret loader accepts a valid secret located beneath a real nested parent directory.
- The adjacent negative regression still verifies rejection when a reparse-point ancestor appears above that real immediate parent. This distinguishes ordinary nested traversal from traversal through a reparse point.
- Test/documentation-only. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Align POSIX secret permission regression with exact-mode diagnostic (2026-12-26)
- The stricter POSIX loader now reports that secret files must use exactly mode 0600 or 0400. Updated the group/other-readable regression to assert this current diagnostic instead of the former `chmod 600` wording.
- The production permission check remains strict; this fixes a stale test expectation only. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject special POSIX permission bits on secret files (2026-12-26)
- Added a POSIX regression that sets the set-user-ID bit on an otherwise owner-only secret file and verifies the loader rejects it. This covers the special-bit portion of the exact `0600`/`0400` mode contract, in addition to the existing owner-execute regression.
- Production validation remains unchanged and masks the full `07777` permission field. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject all POSIX special permission bits on secret files (2026-12-26)
- Extended the exact-mode regression coverage beyond set-user-ID: set-group-ID and sticky bits are now independently applied to otherwise owner-only secret files and must also be rejected.
- Production validation remains unchanged and checks the complete `07777` permission field. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Cover accepted 0600 and group-writable secret-file modes (2026-12-26)
- Added explicit POSIX coverage that exact mode `0600` is accepted and a group-writable file is rejected. Together with the existing `0400` positive case and broader permission regressions, this checks both documented accepted modes and write-access rejection.
- Production validation remains unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject owner-write-only POSIX secret-file mode (2026-12-26)
- Added a POSIX regression for mode `0200`: a secret file that is writable by its owner but not readable must be refused.
- This explicitly covers a non-accepted owner-only mode alongside the existing exact `0600`/`0400` acceptance tests and other invalid-mode checks. Production validation is unchanged.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Correct owner-write-only secret-file regression expectation (2026-12-26)
- CI showed that mode `0200` is rejected at the operating-system open step because the test process cannot read the file; the loader therefore reports an I/O/read failure before reaching the later exact-mode diagnostic.
- Relaxed only this regression's diagnostic substring check while retaining the required rejection assertion. Tests for readable but unsafe modes continue to verify the exact-mode diagnostic.
- No production code changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Zeroize long HMAC key hashing intermediates (2026-12-26)
- When an HMAC key exceeds SHA-256's 64-byte block size, key normalization now uses an explicitly managed SHA-256 instance and wipes its internal state after finalization.
- The resulting 32-byte digest is securely cleared immediately after it is copied into the HMAC key block. This closes the temporary key-derived stack copies left by the generic SHA-256 helper on this path; the existing key block and ipad/opad buffers continue to be cleared.
- HMAC output and key handling semantics are unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Zeroize HMAC inner digest intermediate (2026-12-26)
- `HmacSha256::compute` now securely clears the 32-byte inner digest immediately after it has been absorbed into the outer SHA-256 working state.
- The digest is derived from the authenticated message and the keyed inner state; retaining it as an ordinary stack temporary until function return was unnecessary. The final MAC output remains unchanged, and the copied inner/outer SHA-256 working states are still wiped before return.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Wipe the previous HMAC schedule when re-keying (2026-12-26)
- `HmacSha256::set_key` now wipes both existing SHA-256 working states before resetting them with a replacement key, preventing the previous key-derived inner/outer schedules from being overwritten without explicit zeroization.
- Added regression coverage for re-keying in both directions: short key to a 131-byte key and back to the short key, checked against the existing RFC 4231 vectors.
- Key and MAC semantics are unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Wipe replaced HMAC schedules during assignment (2026-12-26)
- Replaced default HMAC move construction and copy/move assignment with explicit operations. Assignment wipes the destination's old inner/outer SHA-256 states before copying the replacement schedule; move construction and move assignment also wipe the moved-from object's schedule.
- Added regression checks for copy assignment, source preservation, and move assignment using an RFC 4231 vector.
- Copy construction remains supported and unchanged. MAC results and API behavior are preserved. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Re-key and reuse a moved-from HMAC object (2026-12-26)
- Extended the HMAC move-assignment regression to re-key the moved-from source object and verify it computes the RFC 4231 #6 MAC for a 131-byte key.
- This confirms move assignment leaves the source in a reusable, zeroized state rather than a permanently unusable state; no production behavior changed.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fix HMAC moved-from reuse test fixture scope (2026-12-26)
- CI #1621 exposed that the moved-from-object reuse assertion referenced the long-key fixture variables from a different lexical block.
- Declared the RFC 4231 #6 long key and message in the assignment test's own scope. The test intent and production code are unchanged.
- Exact-SHA CI is required; no PR/merge; `master` remains untouched.


### Zeroize SHA-256 compression working state (2026-12-26)
- `Sha256::compress` now securely clears its 64-word message schedule and eight working variables after folding the round result into the persistent hash state.
- These stack values can be derived from HMAC key-pad blocks and authenticated message data. The hash output and compression result are unchanged; this is explicit stack-temporary cleanup, not a side-channel audit.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Wipe SHA-256 state when finalizing (2026-12-26)
- `Sha256::finish` now clears its local encoded-length scratch and calls `wipe()` after copying the digest to the return value. This also means the one-shot `Sha256::hash` path no longer leaves its finalized internal state and partial-block buffer resident until stack reuse.
- The API contract now explicitly requires `reset()` before reuse; regression coverage checks reset-and-reuse after finalization across the SHA-256 vectors.
- The returned digest is preserved. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Clear SHA-256 partial block on reset (2026-12-26)
- `Sha256::reset()` now securely clears the pending 64-byte message buffer as well as restoring the initial state and counters. This prevents abandoned partial input from remaining in the object after an explicit reset.
- Added a regression that resets after a partial update and verifies the resulting digest is the empty-message SHA-256 value. The test checks behavior; the explicit zeroization is enforced by the implementation.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Make zero-length SHA-256 updates null-safe (2026-12-26)
- Sha256::update(data, 0) now returns before pointer arithmetic or memory operations, so callers may pass a null pointer for an empty update.
- Documented the pointer/length contract and added a regression confirming a null zero-length update leaves the empty-message digest unchanged.
- No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Cover null zero-length SHA-256 updates with buffered input (2026-12-26)
- Extended the null/zero-length update regression to cover both an empty hash and a hash that already contains a buffered partial block.
- The second case verifies that `update(nullptr, 0)` leaves the pending bytes unchanged and produces the known SHA-256 digest for `abc`.
- Test-only; no production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Initialize default HMAC objects with the empty-key schedule (2026-12-26)
- The default `HmacSha256` constructor previously left its inner/outer SHA-256 objects in their plain initial state, so calling `compute` before `set_key` did not calculate a valid HMAC.
- Default construction now initializes the RFC 2104 schedule for an empty key, making the default object a valid, deterministic HMAC instance. Explicit-key construction and later re-keying remain unchanged.
- Added the independently generated empty-key/empty-message SHA-256 HMAC vector (`b613679a…4292c5ad`) as a regression. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Make the crypto header self-contained for initializer-list API (2026-12-26)
- Added the direct `<initializer_list>` include to `Crypto.h`, which publicly declares an API accepting `std::initializer_list<std::span<const std::uint8_t>>`.
- This removes reliance on another standard-library header providing `initializer_list` transitively. No runtime behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject null output buffers in random-byte sources (2026-12-26)
- `os_random` now rejects a null output pointer for non-zero requests while preserving successful zero-length calls. This prevents invalid pointers from reaching platform CSPRNG APIs or the Linux `/dev/urandom` fallback.
- `deterministic_random` applies the same pointer/length contract. The Linux `getrandom` loop also falls back if a call unexpectedly makes zero progress instead of looping forever.
- Added regression checks for null/zero and null/non-zero requests on both random sources. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject null inputs in raw constant-time comparisons (2026-12-26)
- `constant_time_equal` now treats zero-length comparisons as successful before pointer access and rejects null pointers for non-zero lengths, avoiding invalid dereferences while preserving the zero-length span behavior.
- Documented the raw-pointer contract and added regression coverage for null/zero and null/non-zero inputs. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Make `to_bytes` safe for null input (2026-12-26)
- `to_bytes(const char*)` now returns an empty byte vector for a null pointer instead of passing it to `strlen` and invoking undefined behavior.
- Documented the null-as-empty contract and added regression checks for both null and empty-string inputs. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Bind heartbeat session IDs to their authenticated server identity (2026-12-26)
- `ControlPlaneHeartbeatMonitor::authenticated` now treats an existing session as idempotent only when the `ServerID` matches. Reusing the same session ID with a different server identity is rejected instead of silently retaining the old peer entry while reporting success.
- Added regression coverage for same-identity re-registration and mismatched-identity rejection. Heartbeat wire format and normal session lifecycle are unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Report heartbeat timeouts only once per session (2026-12-26)
- The heartbeat monitor now latches a peer as timed out when its outstanding ping reaches the timeout. Subsequent polls do not emit duplicate timeout actions, and inbound heartbeat frames (including a late matching pong) are rejected until the session is disconnected and authenticated again.
- Added deterministic regressions for single-shot timeout reporting and rejection of a late pong. The monitor still leaves session removal to its caller via the existing disconnect lifecycle.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Validate region route target during handoff recovery (2026-12-27)
- Recovery assessment now cross-checks the route's migration target against the journaled handoff target whenever the source still owns the region. A stale or conflicting route can no longer be classified as a valid pre-fence or abort/commit-intent state.
- Target-owned post-fence routes must also be stable (no lingering migration target) before they are classified as awaiting activation.
- Added regressions for a mismatched migration target in pre-fence and abort/authority-commit recovery states. Exact-SHA CI is required; no local build/test was run. No PR/merge; master remains untouched.


### Reject target authority before the handoff commit-intent milestone (2026-12-27)
- Added a direct recovery-assessment regression proving that a journal ending at `FinalDeltaSealed` is a state mismatch when the target already owns the region lease and stable route. The authority transfer cannot be treated as committed before the durable `AuthorityCommitIntent` milestone.
- Production classification already enforced this boundary; this change adds focused regression coverage only. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Cover startup assessment of overlapping region handoffs (2026-12-27)
- Added regression coverage for read-only startup assessment when a region has terminal history plus multiple unresolved transfers. The conflict report must include only unresolved transfer IDs and identify the differing target while preserving the source/epoch identity.
- The test also verifies terminal `Aborted` history remains independently classified and that assessment does not mutate the authority lease, route, or journal. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Detect authority and route disagreement during startup assessment (2026-12-27)
- Added a regression simulating a crash after the durable region lease is fenced to the target but before the process-local route is published. Startup assessment must report the target lease/source route disagreement and require host inspection.
- The test also verifies the read-only assessment preserves both sides of the split evidence and does not mutate the lease, route, or journal. Production behavior is unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject empty authority pages with forged pagination cursors (2026-12-27)
- Keyset reconciliation now requires an empty terminal page to return the same cursor supplied by the caller. An empty page cannot advance the scan cursor because no lease key proves that progress; accepting it could silently skip regions during startup reconciliation.
- Added a regression using a nonzero input cursor and a forged later cursor, verifying rejection before any route mutation. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fence startup routing scans with an authority registry revision (2026-12-27)
- `RegionAuthorityPage` now carries a monotonic registry-wide revision captured with the page contents. The in-memory authority store increments it on successful lease creation and transfer, and refuses mutations rather than wrapping the revision counter.
- `RegionRoutingBootstrap` records the first page revision and fails closed with `AuthorityChanged` if a later page observes a different revision. This prevents a multi-page startup pass from reporting Ready after a lease mutation or a key inserted behind the cursor.
- Updated the pagination regression to prove a mutation invalidates the pass and a fresh stable pass converges. Production shared stores must implement the same atomic page/revision contract; the revision fence detects changes during a scan but does not freeze the registry after the final page.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reject changed authority pages before applying their routes (2026-12-27)
- `RegionMigrationCoordinator::reconcile_page` now accepts the revision observed on the previous bootstrap page and compares it with the newly fetched page before mutating the local routing directory.
- A mismatch is returned explicitly as `authority_changed`; `RegionRoutingBootstrap` fails closed without applying any lease from that inconsistent page. This avoids leaving additional routes from a page that invalidated the startup scan.
- Added a regression proving that the second page's lease is not published after the authority revision changes between pages. Earlier pages remain provisional and admission must stay closed until a fresh full pass converges. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

 
### Verify authority revision mutation semantics (2026-12-27)
- Added regression coverage for the in-memory authority revision contract: same-owner idempotent assignment and rejected assignment/transfer leave the registry revision unchanged; a successful transfer advances it exactly once.
- This guards against spurious bootstrap invalidations and ensures failed compare-and-swap attempts cannot masquerade as committed registry changes. No production behavior changed. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Verify serving admission across an out-of-band authority transfer (2026-12-27)
- Extended the admission-gate regression to cover serving, not only mutation commits, when the authoritative lease changes before the local route is reconciled.
- Both the stale local owner and the new authority are denied while the route/lease evidence disagrees. After explicit route reconciliation, the old owner remains fenced and only the new owner at the committed epoch is admitted.
- Test/documentation-only; the admission gate and coordinator behavior are unchanged. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Recheck authority revision before publishing bootstrap readiness (2026-12-27)
- Added an authority-store revision validation operation and made the bootstrap perform a final point-in-time revision check after the terminal page has been reconciled but before it publishes Ready.
- A registry mutation in the gap after the last page can no longer be silently accepted as a successful startup pass. A mismatch fails closed with AuthorityChanged and requires a fresh full scan.
- This check is deliberately not described as a lock or lease: mutations can still occur after the check. Region serving must continue to verify the live authoritative lease, and durable mutations must retain their atomic epoch fence. Updated the in-memory store and test fake; production shared stores must implement the revision check against their authoritative revision source.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Verify authority revision fence semantics (2026-12-27)
- Added direct coverage for the in-memory store's point-in-time revision check: the current revision passes, rejected/idempotent operations preserve it, and a successful ownership transfer invalidates the previous revision while the newly observed revision passes.
- This tests the exact store operation used by startup bootstrap readiness, separately from the end-to-end terminal-page race regression. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Keep admission closed across failed paginated authority scans (2026-12-27)
- Extended the revision-change-during-pagination regression through the host-facing `RegionRoutingAdmissionGate`: a route reconciled from the first page remains inadmissible while the scan is incomplete and after a later page detects a registry revision change.
- The test also verifies that a fresh stable full scan admits only the new owner/epoch and continues to reject the former owner. This makes the fail-closed contract explicit across the partial-reconciliation/retry lifecycle.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fence empty authority bootstrap scans against concurrent mutation (2026-12-27)
- Added a regression for the zero-lease/empty-terminal-page path: if the authority revision changes after the empty page is read but before readiness publication, bootstrap must fail with AuthorityChanged rather than treating the empty view as current.
- This closes the empty-registry variant of the final-page race and keeps startup fail-closed even when the stale page contains no lease rows. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Verify bootstrap recovery after terminal authority revision invalidation (2026-12-27)
- Extended the terminal-page revision-race regression: after the store reports the revision as current again, restarting bootstrap must perform a fresh scan and reach Ready with no stale failure state.
- This verifies the operational recovery path, not only fail-closed detection, after a point-in-time authority fence invalidates startup. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Recover bootstrap after an invalidated empty authority scan (2026-12-27)
- Added a regression for the empty-registry startup edge: a first lease created after an empty terminal-page read invalidates readiness, and a fresh bootstrap pass must discover and reconcile that lease.
- The test verifies both recovered Ready status and publication of the newly authoritative route; this complements the non-empty terminal-page retry coverage.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Specify the shared durable region authority contract (2026-12-27)
- Added ADR-0009 defining the production authority-store semantics required beyond the in-memory `RegionAuthority`: linearizable owner/epoch CAS, globally monotonic revision updates in the same transaction, atomic page/revision snapshots, restart durability, and fail-closed restore/migration behavior.
- Explicitly records that the current in-memory implementation is not suitable for multi-process production and that a file-backed shortcut is unacceptable without cross-process transactional guarantees.
- No backend vendor or production adapter is claimed as implemented. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### PostgreSQL authority schema foundation (2026-12-27)
- Added the initial PostgreSQL DDL for the shared region-authority registry: a singleton global revision row and a region lease table with unique region IDs, non-zero owner/epoch constraints, and full uint64 range bounds (rather than signed BIGINT).
- The migration documents the required transaction protocol: serialize mutations on the revision row, perform expected-owner/epoch CAS, increment revision once in the same transaction, and read page rows plus revision from one repeatable-read snapshot. This is schema groundwork only; no PostgreSQL adapter or production backend is implemented yet.
- Existing CI does not provision PostgreSQL and the project has no database client dependency. The next implementation step must add an optional PostgreSQL client adapter and real multi-connection integration tests without making PostgreSQL mandatory for ordinary builds.
- No local build/test was run. Exact-SHA CI is required; no PR/merge; master remains untouched.


### PostgreSQL authority adapter first implementation (2026-12-27)
- Added optional `DWE_WITH_POSTGRESQL` CMake feature and a libpq-backed `PostgreSqlRegionAuthorityStore`; default builds remain independent of PostgreSQL client libraries.
- The adapter opens a connection per operation (safe to share as an object across threads), serializes mutations by locking the singleton revision row, applies owner/epoch compare-and-swap, and reads page rows plus registry revision in a repeatable-read read-only transaction.
- Added a Linux CI job that installs `libpq-dev` and compiles the optional adapter. This is compile coverage only: database-backed integration tests, migration/bootstrap orchestration, connection pooling/timeouts, and production deployment wiring remain outstanding. Do not treat the adapter as production-validated until those tests exist.


### PostgreSQL authority integration coverage (2026-12-27)
- Replaced compile-only PostgreSQL CI coverage with a PostgreSQL 17 service-backed integration job. CI applies the checked-in schema migration to an isolated database, resets its lease/revision tables, then builds and runs a dedicated libpq integration executable.
- The integration test covers initial assignment and revision increments, same-owner idempotency, conflicting assignment rejection, owner/epoch transfer CAS, stale-transfer rejection, two concurrent transfers racing on the same expected epoch (exactly one winner), bounded keyset pagination/cursor/revision data, adapter-instance recreation, and invalid page limits.
- This is database-backed CI coverage, not production deployment validation: pooling, connection timeouts/retries, migration orchestration, backup/restore fencing, and operational observability remain outstanding.
- No local PostgreSQL service was available in this workflow; rely on exact-SHA CI for compile and database integration results. No PR/merge; `master` remains untouched.


### PostgreSQL concurrent assignment coverage (2026-12-27)
- Extended the PostgreSQL 17 integration test with concurrent same-owner assignment retries and competing-owner assignment attempts for the same previously absent region.
- The same-owner race must return success to both callers while creating one epoch-1 lease and incrementing the registry revision once. The competing-owner race must have exactly one winner, preserve one epoch-1 lease, and increment revision once.
- Added a stale `can_transfer` preflight regression after a successful ownership change. The preflight remains advisory; the decisive CAS is still `transfer()`.
- No local PostgreSQL service was available; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Verify PostgreSQL assignment races across independent adapter instances (2026-12-27)
- Extended the PostgreSQL integration test so concurrent same-owner retries and competing-owner assignments execute through two separately constructed adapter objects, each opening its own database connection.
- The same-owner race must succeed for both callers while creating one epoch-1 lease and advancing the registry revision once. The competing-owner race must have exactly one winner and likewise advance the revision once.
- This complements the independent-instance transfer CAS test and verifies that assignment correctness is provided by the shared database transaction protocol rather than shared object state. No local PostgreSQL service was available; exact-SHA CI is required. No PR/merge; master remains untouched.

### Test authoritative reconciliation after an uncertain PostgreSQL transfer result (2026-12-27)
- Added an integration scenario that deliberately discards the transfer call's acknowledgement, then resolves the outcome through a separately constructed adapter by reading the durable lease and global revision.
- The test verifies the committed target owner/epoch and revision, then retries the original expected-owner/epoch CAS and confirms it is rejected without changing the lease or revision.
- This exercises the read/reconcile rule and guards against unsafe blind replay. It does not simulate a TCP connection drop or a lost PostgreSQL COMMIT response; fault-injected commit ambiguity remains a separate integration gap. No local PostgreSQL service was available; exact-SHA CI is required. No PR/merge; master remains untouched.


### Correct embedded-NUL regression literals (2026-12-28)
- Corrected the C++ character literals in the PostgreSQL connection-string guard and its integration test from the multi-character `'\\0'` spelling to the actual NUL character literal `'\0'`.
- The previous spelling compiled with `-Wmultichar` and did not test or reject embedded NUL bytes. The corrected test now inserts a real NUL byte before a trailing connection-string suffix, verifying fail-closed behavior. Exact-SHA CI is required; no local build/test was run. No PR/merge; `master` remains untouched.


### Bound PostgreSQL statement execution and lock waits (2026-12-28)
- Added per-store PostgreSQL timeout options: a 5-second default `statement_timeout` and 2-second default `lock_timeout`, independently configurable in milliseconds; zero explicitly disables the corresponding bound.
- Every short-lived adapter connection applies both settings with parameterized `set_config` before exposing the session to store operations. Connection establishment remains separately bounded by `connect_timeout`.
- Added a database integration regression that holds the singleton revision row from a second session and verifies a store configured with a 100 ms lock timeout fails its mutation within a bounded interval.
- These limits apply per SQL statement / individual lock wait, not to the total duration of a multi-statement store operation. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Validate PostgreSQL statement and lock timeout configuration (2026-12-28)
- PostgreSQL timeout settings are non-negative 32-bit millisecond values. The adapter now rejects negative or out-of-range `statement_timeout` / `lock_timeout` options before opening a network connection; zero remains the documented way to disable either bound.
- Added integration regressions for negative and oversized options, using the configured database connection string to verify rejection without relying on network failure. Exact-SHA CI is required; no local build/PostgreSQL test was run. No PR/merge; `master` remains untouched.

### Preserve PostgreSQL integration-test baseline before timeout recovery checks (2026-12-28)
- Moved the lock/statement-timeout and post-timeout recovery scenario after the baseline revision, lease, concurrency, pagination, and reconciliation assertions. Its successful recovery assignments intentionally mutate the registry revision, so running it first invalidated the earlier tests' expected zero-based revision sequence and caused cascading failures.
- The timeout scenario still verifies both independent timeout bounds and successful follow-up operations; it now runs after the tests that require a clean revision baseline. Exact-SHA CI is required; no local build/PostgreSQL test was run. No PR/merge; `master` remains untouched.

### Fix PostgreSQL timeout test resource cleanup placement (2026-12-28)
- The timeout scenario was moved below the baseline integration assertions, but its `PGconn* blocker` declaration moved with it while the connection cleanup statement remained at the original location. The PostgreSQL-enabled build caught the out-of-scope reference. Moved `PQfinish(blocker)` alongside the timeout scenario, after its lock has been rolled back and recovery checks have completed. Exact-SHA CI is required; no local build/PostgreSQL test was run. No PR/merge; `master` remains untouched.
 
### Fall back from a corrupt active handoff checkpoint (2026-12-28)
- Added a generation-recovery regression where the active manifest remains valid but its referenced immutable checkpoint is corrupted. Recovery must reject the active candidate, load the previous complete generation, and expose only the previous checkpoint's sequence and transfer state.
- The fixture restores the active checkpoint after the assertion so later generation tests remain isolated. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.
### Fall back when an active handoff checkpoint is missing (2026-12-28)
- Added a recovery regression distinct from corrupt-file and ambiguous-I/O cases: when the active manifest is valid but its checkpoint file is absent, recovery must select the previous complete generation and preserve its validated sequence/transfer state.
- The fixture restores the active checkpoint afterward to keep later log-segment tests independent. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Separate DWHL active-segment header codec (2026-12-28)
- Extracted DWHL v1's fixed 32-byte generation/base-sequence header into independently callable encode/decode operations. An active mutable segment can durably write this header once and append fixed-size journal records without rebuilding the complete segment image after every append.
- Header decoding validates magic, version, generation/base bounds, and checksum before changing caller outputs. The immutable segment codec now shares the same header implementation, keeping active and sealed segment identities byte-compatible.
- This is a format primitive only: no active-file append adapter, atomic active-segment pointer, rotation orchestration, or manifest handoff is claimed yet. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Validate individual active-segment append records (2026-12-28)
- Added a DWHL append-record encoder that validates the record and requires its sequence to equal the caller's expected next sequence, rejecting zero and exhausted sequence space. This lets a future active-file writer append one encoded record directly after the standalone segment header without re-encoding the existing suffix.
- Added coverage for the valid next record, a sequence gap, and sequence exhaustion. This remains a codec primitive; durable file append and rotation are not yet integrated. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Durable mutable DWHL active-segment writer (2026-12-28)
- Added a dedicated file-backed active-segment adapter. It persists the DWHL header once, appends one fixed-size checksummed journal record at a time, and never rewrites the existing suffix. Every operation requires the shared journal coordination lock; POSIX paths are pinned with no-follow directory/file opens, and Windows opens reject reparse points.
- Append validates the stored generation/base identity, file alignment, expected sequence derived from the durable file length, and the previous record's sequence before writing. It enforces a byte limit, flushes the file (and parent directory on POSIX), and reports ambiguous post-write failures as Indeterminate. Loading validates the entire segment codec before exposing output.
- Added tests for idempotent/conflicting initialization, append/reopen, sequence gaps, capacity limits, and checksum corruption. This is a standalone active-segment writer primitive: no atomic rotation, manifest handoff, legacy journal migration, or generation GC is claimed. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Preserve checkpoint base across active-suffix appends (2026-12-28)
- RegionHandoffJournal now retains the validated checkpoint used for recovery. When a caller appends under the journal-wide lock, it refreshes from that checkpoint plus the current suffix instead of replaying the suffix as a legacy sequence-1 journal.
- Checkpoint capture uses the same checkpoint-aware refresh path. This is a prerequisite for an active segment whose first sequence is checkpoint.last_global_sequence + 1; it does not itself rotate files, publish manifests, or migrate legacy journals.
- Added regressions for two consecutive locked appends after checkpoint recovery. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Adapt the journal state machine to mutable active segments (2026-12-28)
- Added `FileRegionHandoffJournalActiveSegmentAdapter`, an `IRegionHandoffJournalStore` bridge over the DWHL active-segment writer. It requires the exact journal coordination lock instance, validates encoded records, maps ambiguous writes to `Indeterminate`, and exposes the validated active suffix to checkpoint recovery.
- Added a regression that recovers from a checkpoint plus an empty active segment, then appends two contiguous records through the existing `RegionHandoffJournal::append` API and verifies the persisted suffix.
- This connects journal append/replay to the mutable segment primitive. It does not yet orchestrate checkpoint rotation, manifest publication, active-file replacement, legacy migration, or generation garbage collection. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

 
### Recover mutable active-segment suffixes from a committed generation (2026-12-28)
- Added a generation-recovery path for the rotation layout where the manifest commits an immutable empty DWHL boundary segment and subsequent appends go to a generation-bound mutable active file.
- Recovery validates the manifest candidate, checkpoint digest, and immutable empty segment identity/digest, then loads and replays the mutable active suffix before exposing journal state. The resolver overload selects the active segment by manifest generation, allowing previous-manifest fallback to use its own retained mutable file; ambiguous I/O remains fail-closed.
- This closes the restart gap for post-checkpoint active appends. It is not yet a complete rotation coordinator: callers must still quiesce writers, create the next active file before manifest commit, publish the checkpoint/boundary manifest, and switch the live adapter only after commit. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.


### Switch a live journal adapter between generation-bound active files (2026-12-28)
- Changed the active-segment adapter to hold a rebindable segment reference and added `switch_to`. A switch requires the exact currently owned coordination lock and a target file whose DWHL header, generation, base sequence, and complete contents validate before the adapter changes its target.
- Added a regression that appends to the old generation, captures a checkpoint, initializes a new generation-specific active file, switches the adapter, recovers from the checkpoint, and verifies subsequent appends land only in the new file while the old suffix remains intact.
- This is the live-writer handoff primitive, not the full atomic rotation coordinator. Callers must still publish and confirm the manifest commit before invoking `switch_to`; ambiguous manifest outcomes must not switch. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Coordinate durable active journal generation rotation (2026-12-28)
- Added `FileRegionHandoffJournalRotation` to run the generation handoff under the shared coordination lock: refresh/capture the checkpoint from the current writer, initialize and validate the generation-specific empty active file, publish checkpoint plus immutable empty boundary and manifest, then rebind the live adapter only after a confirmed manifest commit.
- An ambiguous publish result leaves the old live writer selected; recovery after a crash can discover the manifest commit and open the new generation. A post-commit in-memory switch failure is reported separately because the durable manifest has already advanced.
- Added an end-to-end regression covering pre-rotation append, manifest-backed rotation, post-rotation append routing, and restart recovery of both transfers. The caller must quiesce local journal users while holding the cross-process lock. No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Recover a journal rotation after a lost manifest-commit acknowledgement (2026-12-29)
- Added a rotation regression in which manifest publication durably commits the new generation but the publisher reports an indeterminate outcome, modeling a lost acknowledgement after the commit point.
- The live writer remains on the old segment and is not used for further appends after the ambiguous result. The test verifies the committed manifest references the new generation and that restart recovery opens its prepared active file and restores the checkpointed record.
- This establishes the required reconciliation path after an uncertain commit; callers must stop writes and resolve the durable manifest before resuming. No local build/test was run; exact-SHA CI is required. No PR/merge; master remains untouched.

- Extended the lost-acknowledgement regression to retry the exact same generation while writes remain quiesced. The idempotent `AlreadyCurrent` result must rebind the live writer, after which a new suffix append is recovered together with the checkpointed history.


### Retry a committed journal rotation after live-writer rebind failure (2026-12-29)
- Added a failure-window regression where the manifest publication succeeds durably but the prepared mutable active file becomes unavailable before the adapter can switch. Rotation must report `CommittedSwitchFailed` while leaving the committed manifest authoritative and the old writer selected.
- After restoring the prepared active file, retrying the same generation must return `AlreadyCurrent`, rebind the writer, and permit suffix appends. Restart recovery must reconstruct both the checkpointed history and the post-retry suffix. This distinguishes a durable commit from a failed in-memory handoff and verifies idempotent reconciliation. The regression also releases the original coordination lock and reconstructs fresh store objects before recovery, checking that the committed state is sufficient without the prior process's in-memory objects.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Hold the local transaction gate throughout active-generation recovery (2026-12-29)
- Extended the active mutable-suffix recovery entry point to acquire the coordination lock's process-local transaction guard before checking lock ownership and retain it through manifest candidate validation, checkpoint/segment reads, suffix replay, and live journal replacement.
- This closes the race where an append or rotation sharing the same lock object could begin after the ownership check but while active recovery was still staging/replacing journal state. The guard complements, rather than replaces, the cross-process OS lock. Exact-SHA CI is required; no local build/test was run. No PR/merge; master remains untouched.


### Fall back when a committed mutable active file is missing (2026-12-29)
- Extended active-generation recovery coverage beyond a resolver returning no store: the resolver now returns the correct store object for the active manifest, but its generation-bound mutable file is absent on disk.
- Recovery must classify the missing file as an unavailable candidate and restore the retained previous manifest's own active segment, including its validated checkpoint/suffix state. This distinguishes a missing file from ambiguous I/O (such as a directory or unreadable path), which must remain fail-closed. Exact-SHA CI is required; no local build/test was run. No PR/merge; master remains untouched.


### Require manifest-backed recovery after an uncertain rotation (2026-12-29)
- Split the general recovery fence from the stronger generation-ambiguity fence. After an indeterminate rotation or a post-commit writer handoff failure, legacy `recover(store)` now refuses to replay the currently bound adapter; otherwise an old segment could be mistaken for the authoritative journal and clear the write fence.
- Successful checkpoint-based recovery clears both fences, and manifest-driven active-generation recovery remains the supported path for resolving the uncertain commit. Added a regression that attempts legacy recovery through the stale pre-rotation writer and verifies the fence remains active before fresh generation recovery.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Reconcile uncertain rotation through the committed manifest (2026-12-29)
- Retrying a rotation after an indeterminate manifest acknowledgement or failed active-writer switch now performs manifest-backed active-generation recovery before attempting any checkpoint capture. The retry verifies the active candidate, obtains its checkpoint base, and rebinds the mutable writer to that committed generation; it does not read the stale pre-rotation adapter.
- This preserves the stronger recovery fence while allowing idempotent same-generation reconciliation. Existing retry regressions cover lost manifest acknowledgement, post-commit writer-switch failure, append after reconciliation, and fresh-process suffix recovery.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.


### Fall back from a corrupt mutable active segment (2026-12-30)
- Added active-generation recovery regression coverage where the active manifest resolves to an existing mutable segment file whose DWHL header is malformed, while the previous manifest's generation-specific active segment remains valid.
- Recovery must classify the active candidate as verifiably invalid and return `RecoveredPrevious`, replaying the previous generation's validated suffix. This complements the existing missing-file fallback and ambiguous-I/O fail-closed tests; it does not weaken fail-closed handling for unreadable paths.
- No local build/test was run; exact-SHA CI is required. No PR/merge; `master` remains untouched.

### Non-destructive v1 journal migration (2026-12-30)
- Added a one-way migration coordinator that validates the entire legacy sequence-1 journal under the shared journal lock, captures a checkpoint, initializes a clean generation-bound active suffix, publishes the immutable boundary and manifest, then switches the live writer and re-anchors the journal.
- The legacy v1 file is never rewritten, truncated, renamed, or deleted. If manifest publication is indeterminate, the migration inspects the active manifest and fences legacy appends whenever the generation commit may have occurred. Added coverage for migration, unchanged legacy bytes, post-migration append, and restart recovery.
- Exact-SHA CI is required; no local build/test was run. No PR/merge; work stays on the migration feature branch.


### Define fail-closed generation garbage collection contract (2026-12-30)
- Specified GC as a separate exclusive maintenance transaction under the same cross-process lock and process-local transaction gate used by append, rotation, and recovery.
- GC must require a valid active manifest and a valid previous manifest when present, then fully verify every referenced checkpoint and immutable sealed segment before considering deletion. Any malformed manifest, missing/corrupt referenced file, or ambiguous I/O aborts before deletion.
- Only explicitly inventoried immutable checkpoint and sealed-segment files not referenced by either retained manifest may be candidates. Mutable active files, v1 journal, manifests, temporary files, and unknown files are excluded. Deletion must use pinned no-follow directory handles and stop on ambiguous durability outcomes; a later pass may retry remaining files.
- Initial API should expose a dry-run plan and bounded explicit candidate inventory. Mutable active-segment retention remains out of scope because its paths are resolver-owned. This is the safety contract; implementation and exact-SHA CI remain pending. No local build/test; no PR/merge; master untouched.


### Integrate secure inventory with journal generation GC planning (2026-12-30)

- Added `plan_from_directories`, which enumerates only canonical immutable checkpoint and sealed-segment files and feeds the bounded inventory into the existing dry-run planner.
- The process-local transaction gate is held across both directory inventories, strict manifest loading, and retained-generation validation; callers must hold the same exclusive cross-process coordination lock. Inventory errors fail closed and no files are deleted.

### Add dry-run journal generation GC planner (2026-12-30)

- Added an explicit, bounded candidate-inventory planner; it does not enumerate directories or delete files.
- Strictly loads active and optional previous manifests, then validates every retained checkpoint and immutable segment against generation, base sequence, codec and manifest digest before producing a plan.
- Filters retained checkpoint/log generation IDs, rejects zero/duplicate IDs and over-limit inventories, and returns deterministic sorted obsolete ID lists.
- Mutable active segments, manifests, temporary files, legacy v1 journals and unknown files are outside the candidate model.
- This is planning-only. Secure file inventory verification and deletion APIs remain pending; no deletion is performed.

### Implement fail-closed immutable generation collection (2026-12-30)
- Added `collect_from_directories`: holds the journal-wide coordination lock and process-local transaction gate across inventory, strict active/previous manifest validation, retained checkpoint/segment digest validation, and deletion.
- Deletes only canonical immutable checkpoint and sealed-segment candidates outside the active/previous protected set. POSIX uses no-follow directory-relative opens, inode identity revalidation, `unlinkat`, and directory `fsync`; Windows opens the target with `FILE_FLAG_OPEN_REPARSE_POINT`, rejects reparse points/directories, and marks the opened file handle for deletion.
- Any failed or ambiguous deletion/durability confirmation stops the run with `Indeterminate`; already removed unreferenced files are not restored and the next run replans from disk. No manifest, mutable active segment, temp file, legacy journal, or unknown file is targeted.
- Added success and fail-closed tests: if either retained manifest points to a missing/corrupt immutable generation, GC must leave all orphan candidates untouched. Cross-platform CI is required; no local build/test is claimed.
- Trust boundary: the coordination lock serializes cooperating journal processes. The GC API is not intended to defend against an untrusted process that can mutate these directories concurrently outside that lock.

### Verify active and previous generation retention during GC (2026-12-31)
- Added a rotation-backed regression test that publishes a second valid generation, making the first generation the retained previous manifest.
- The collection pass must preserve both active and previous checkpoint/segment files while deleting only an unrelated immutable generation.
- No local build/test claimed; exact-SHA CI is required.


### Fix active/previous journal GC retention test compilation (2026-12-31)
- Corrected the test fixture to use the public `RegionHandoffJournal*StoreResult` enum names exported by the checkpoint, segment, and manifest stores. The previous `FileRegionHandoffJournal*StoreResult` names did not exist and caused all build variants compiling `RegionHandoffJournalTests.cpp` to fail.
- Re-run the full CI matrix against the exact correction commit; no local build/test was run. No PR/merge; `master` remains untouched.


### Fix failed-recovery manifest generation fixture (2026-12-31)
- The full CI matrix exposed a stale-generation fixture: after restoring the active manifest to generation 3, the test attempted to publish a different manifest also at generation 3. The manifest store correctly rejected that as `StaleGeneration`, so the intended all-candidates-invalid recovery assertion was never reached.
- Advance the deliberately corrupted manifest to generation 4. Publication now performs a real newer-generation rotation, leaving both active and previous candidates invalid for the recovery test. Assertions remain strict; no production behavior was changed. Exact-SHA CI required; no PR/merge.


### Publish GC completion details only after a fully successful pass (2026-12-31)
- `collect_from_directories` no longer writes its optional output plan before deleting files. The output is populated only when every candidate deletion and platform durability check succeeds and the result is `Collected`.
- If collection stops with `Indeterminate`, the output remains empty. Some earlier unreferenced files may already have been removed, so callers must re-inventory and re-plan rather than treating the original candidate list as a completed result.
- This does not change the fail-closed retention validation or deletion set. Exact-SHA CI is required; no local build/test claimed. No PR/merge; `master` remains untouched.


### Test partial journal generation GC failure (2026-12-31)
- Extracted the ordered candidate-removal result handling into a small internal helper used by the platform deletion implementations.
- Added deterministic fault-injection coverage: the first candidate removal succeeds, the next fails, and collection returns `Indeterminate` with an empty completion plan. A success-path assertion confirms the plan is published only after all candidates complete.
- The production deletion primitives remain platform-specific and unchanged in their safety checks. Exact-SHA CI required; no local build/test claimed. No PR/merge; `master` remains untouched.


### Complete fail-closed immutable journal generation garbage collection (2026-12-31)
- Implemented the maintenance pass after the dry-run planner and secure canonical inventory were in place. It strictly validates the active and optional previous manifest slots and every referenced checkpoint/sealed segment before deleting any candidate; both retained generations are protected.
- Deletes only canonical unreferenced immutable checkpoint and sealed-segment files. POSIX uses no-follow directory-relative handles, inode identity validation, `unlinkat`, and parent-directory `fsync`. Windows uses an opened handle with reparse-point rejection and delete disposition; successful close confirms the OS accepted the deletion request, but this implementation does not claim power-loss durability for Windows directory metadata.
- Partial/ambiguous deletion returns `Indeterminate`; the completion plan remains empty unless all candidates complete. Recovery evidence (active/previous references), mutable active files, manifests, temporary files, legacy v1 journal, and unknown files are excluded.
- Exact-SHA CI for `5e6b7ab85c089347dbe3b512ce963c416803cf5c` passed all 7 required jobs (workflow `52873542218`). No local build/test claimed. No PR/merge; work remains on the feature branch.


### Clarify generation-GC directory trust boundary (2026-12-31)
- Reviewed the final deletion path against hostile concurrent filesystem mutation. POSIX pins the directory handle and checks the candidate's device/inode before `unlinkat`, but check-and-unlink is not atomic against a process that ignores the journal lock and races directory-entry replacement.
- Windows rejects reparse-point targets on the opened file handle, but currently resolves the candidate through a pathname rather than a pinned parent-directory handle. It does not defend against an untrusted process that can replace or redirect the generation-directory path outside the coordination protocol.
- Clarified the operational requirement: generation directories and parent paths must be writable only by trusted service principals that honor the coordination lock. This does not change behavior; it makes the existing threat boundary explicit. Exact-SHA CI required; no local build/test claimed.


### Fail-closed recovery on mutable active-segment I/O errors (2026-12-31)
- Added a POSIX regression where the active manifest's mutable DWHL file is replaced with a symlink to the retained previous generation's file.
- `recover_active` must return `Indeterminate` for the ambiguous no-follow I/O failure instead of silently falling back to the previous manifest. The test restores the staged active file after exercising recovery.
- Exact-SHA CI is required; no local build/test claimed. No PR/merge; work remains on the migration feature branch.


### Exercise mutable active-segment reparse rejection on Windows (2026-12-31)
- Extended the mutable active-segment ambiguous-I/O regression to Windows using a symbolic-link reparse point, where the platform permits unprivileged symlink creation.
- The same assertion applies: `recover_active` must return `Indeterminate` rather than falling back to the previous manifest. The test restores the staged active file; Windows environments that disallow symlink creation skip this platform-specific fixture.
- Exact-SHA CI is required; no local build/test claimed. No PR/merge; work remains on the migration feature branch.


### Bound startup snapshot-store inventory (2026-12-31)
- Added a configurable maximum number of directory entries inspected by FileRegionStateSnapshotStore; the default is 100,000 and zero is rejected as invalid configuration.
- Exceeding the limit aborts the scan with file_too_large. The read-only inspect() surface reports the store as Unreadable, preventing a partial inventory from being mistaken for a healthy snapshot store. No entries are deleted or skipped.
- Added a regression using a deliberately small limit. Exact-SHA CI is required; no local build/test claimed. No PR/merge; master remains untouched.


### Scale snapshot reconciliation lookups (2026-12-31)
- Snapshot-to-journal reconciliation now sorts journal record references and uses binary search for transfer IDs and duplicate identities, avoiding repeated linear scans for each inventory entry.
- Observed snapshot IDs remain ordered as findings are collected; missing journal milestones are checked with logarithmic lookup. The operation remains read-only and preserves duplicate-ID fail-closed behavior.
- Added a 2,048-entry orphan-inventory regression to exercise large reconciliation sets. Exact-SHA CI is required; no local build/test claimed.


### Scale combined startup handoff assessment (2026-12-31)
- Replaced per-transfer full scans of snapshot reconciliation findings with a sorted transfer-ID index and equal-range lookup; store-wide findings remain visible to every transfer.
- Replaced repeated linear searches for existing region conflicts with a region-ID index while preserving first-seen conflict ordering and transfer ordering.
- Added a 2,048-transfer startup assessment regression that verifies transfer-scoped findings are attributed exactly and unrelated regions are not reported as conflicts.
- Exact-SHA CI is required; no local build/test claimed. No PR/merge; work remains on the feature branch.

### Verify stale snapshot temporary files do not block publication (2026-12-31)
- Extended the file-backed snapshot-store regression: after creating an interrupted-write-style temporary file for transfer 9200, a fresh immutable snapshot with transfer ID 9200 must still publish and read through the normal create-only path.
- The stale temporary file must remain untouched and visible to read-only inventory; startup inspection does not silently adopt or delete it. This keeps cleanup under explicit host/operator reconciliation rather than guessing that a temporary file is abandoned.
- Exact-SHA CI is required; no local build/test was run. No PR/merge; `master` remains untouched.

### Existing unreadable snapshot destination protection (2026-12-31)
- Added a filesystem regression for an existing malformed immutable destination (`9201.dwss`).
- A retry for that transfer ID returns `Indeterminate` rather than replacing or adopting the unreadable file.
- The test verifies the destination bytes remain unchanged after the rejected publication.
- This preserves create-only semantics when an existing destination cannot be validated; operator/startup reconciliation remains responsible for the damaged record.
- No local build or test run was performed; GitHub Actions validates the commit.

### Snapshot temporary-name collision retry (2026-12-31)
- Snapshot publication now retries a bounded number of unique temporary names when exclusive creation finds an existing stale temporary file.
- This handles process-ID reuse after a restart, when the process-local counter restarts and an old temporary name can collide with the first new publication attempt.
- Non-collision filesystem errors still fail immediately; existing temporary files are never overwritten or removed as part of collision handling.
- No local build or test run was performed; exact-SHA CI is required.


### Test bounded snapshot temporary-name collision retries (2026-12-31)
- Extracted the bounded create/retry decision into a small internal helper used by both Windows and POSIX snapshot publication paths.
- Added deterministic tests for collision-then-success, immediate stop on non-collision errors, and exhaustion after 64 collisions. This directly exercises the retry policy without relying on process-ID/counter guesses in a filesystem fixture.
- Existing create-exclusive OS operations and stale-file preservation semantics remain unchanged. No local build/test was run; exact-SHA CI is required.



### Reject empty durable snapshot records (2026-12-31)
- Tightened the file-backed snapshot decoder to reject zero-length payloads, matching the writer's existing non-empty payload invariant.
- Added a checksum-valid on-disk fixture with a zero payload length. Reads must reject it and a retry must not adopt or overwrite the immutable destination.
- This closes a malformed-record acceptance gap without changing the snapshot wire format. No local build/test was run; exact-SHA CI is required.


### Validate durable snapshot manifest identity fields (2027-01-01)
- The file-backed snapshot adapter now validates manifest identity and sequencing fields on both write and read: region/source/target must be nonzero, source and target must differ, epoch/sequence must be nonzero, and payload/chunk counts must be structurally nonzero and bounded.
- Added coverage for rejecting a checksum-valid on-disk record with a zero source epoch and refusing a write with the same invalid manifest. This prevents checksum integrity from being mistaken for semantic validity.
- No local build/test was run; exact-SHA CI is required. No PR/merge; work remains on the feature branch.


### Validate snapshot payload structure against manifest (2027-01-01)
- Strengthened file-backed snapshot manifest validation to require the encoded payload length to match the manifest entity count using the fixed version-1 entity record size, with overflow-safe bounds on the count.
- Added read/write regressions for a checksum-valid record whose manifest claims a different entity count than the payload.
- This structural check is independent of configurable receiver limits; it does not change the on-disk format.
- No local build/test was run; exact-SHA CI is required.


### Reject symlinked immutable snapshot destinations (2027-01-01)
- Added a POSIX filesystem regression placing a symlink at a canonical snapshot record path.
- Reads must reject the link rather than follow it, and create-only publication must return an indeterminate result without replacing the link or modifying its target.
- The referenced valid snapshot remains readable. No local build/test was run; exact-SHA CI is required.


### Inter-process immutable snapshot publication races (2027-01-01)
- Added POSIX regression coverage that starts two independent OS processes behind a shared pipe barrier and races them to publish the same transfer ID.
- Identical records must be reported durable by both processes; conflicting records must yield exactly one durable publisher and one non-writing loser. Parent process reopens and validates both final records after the children exit.
- This exercises filesystem-level no-replace arbitration independently of the process-local mutex. Windows remains covered by the existing platform CI and same-process independent-instance tests; this new fork-based regression is POSIX-only.
- No local build/test was run; exact-SHA CI is required. No PR/merge; work remains on the feature branch.
