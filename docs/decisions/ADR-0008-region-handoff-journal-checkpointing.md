# ADR-0008: Checkpointed region handoff journal

- **Status:** Accepted; checkpoint capture/API, checkpoint and segment codecs, mutable active-segment append adapter, active/previous manifest publication, manifest-driven recovery, crash-reconciled rotation orchestration, journal transaction coordination, non-destructive v1 migration, and fail-closed immutable generation garbage collection implemented
- **Date:** 2026-12-22
- **Scope:** Durable region handoff journal only

## Context

The current journal is an append-only sequence of fixed-size, checksummed records. Recovery starts at sequence 1, validates every record and every transfer's transition history, and rebuilds the latest record per transfer. The filesystem adapter has a bounded file size, but there is no safe compaction operation.

Deleting old records or keeping only the latest record in the existing file is unsafe: recovery requires a contiguous global sequence beginning at 1, a `Begun` event for every transfer, and the complete transfer-ID identity history. A crash during in-place rewrite could also destroy the only recoverable history.

## Decision

Do not compact or truncate the current journal in place. The intended extension is a versioned checkpoint plus immutable log generations, selected by an atomically replaced manifest.

### Checkpoint contents

A checkpoint represents the complete trusted journal state at global sequence `S`:

- checkpoint format version and generation;
- `last_global_sequence = S` (zero for an empty journal);
- count of transfer entries;
- one latest valid `RegionHandoffJournalRecord` for every transfer ID ever accepted;
- canonical ordering by transfer ID;
- a checksum over the complete canonical checkpoint payload.

The checkpoint must retain terminal transfers as identity tombstones. The current contract rejects reuse of a transfer ID even when the previous transfer is terminal; dropping those identities would silently weaken that invariant. A future bounded tombstone-retention policy requires an explicit transfer-ID uniqueness/reuse contract and is not implied by checkpointing.

Checkpoint validation must reject unsupported versions, malformed lengths, non-canonical ordering, duplicate transfer IDs, invalid records, impossible sequence values, checksum mismatch, and trailing bytes. A checkpoint is a trusted recovery base only after all structural checks pass. The checkpoint's latest records are not replayed as if they were original `Begun` events; their already-validated transition history is represented by the checkpoint integrity boundary.

### Log generations

Each log segment has a versioned header containing its generation and base sequence. Its first record must have sequence `S + 1`; subsequent records must be contiguous. Recovery loads the selected checkpoint, seeds the latest-record and transfer-identity maps from it, then validates and replays only the segment suffix using the existing transition and immutable-milestone rules.

A segment whose generation/base sequence does not match the manifest/checkpoint is rejected. Torn or corrupt suffix records remain fail-closed; they are not silently truncated.

### Crash-safe publication protocol

All checkpoint/rotation work is serialized with journal appends under the same cross-process writer lock.

1. Capture a stable journal state at sequence `S` while appends are excluded.
2. Write a uniquely named temporary checkpoint; flush its contents and verify it by reading it back.
3. Publish the immutable checkpoint generation and flush the containing directory.
4. Create a new empty log segment with base sequence `S`; flush the segment and directory.
5. Write a new manifest to a temporary file. It names the checkpoint generation, log generation, base sequence, and integrity digests.
6. Flush the temporary manifest, atomically replace the active manifest, then flush the containing directory.
7. Only after the new manifest is durable may older log segments/checkpoints be considered for garbage collection. Keep at least one previous manifest generation and all files it references until a later verified startup/backup policy permits deletion.

The manifest is the commit point. Before its atomic replacement, recovery uses the previous manifest and old log. After replacement, recovery uses the new checkpoint and new segment. Orphan temporary or unreferenced generation files are ignored during normal recovery and may be cleaned only by a separate, explicitly safe maintenance pass.

If the platform/filesystem cannot provide the required atomic same-directory replacement and durability semantics, checkpoint rotation must return an indeterminate result and require recovery; it must not fall back to in-place truncation.

### Recovery order

1. Acquire the journal's exclusive recovery lock and prevent concurrent writers.
2. Read and validate the active manifest; if it is corrupt, try the previous manifest generation.
3. Validate every referenced checkpoint/segment identity, version, size and digest.
4. Load checkpoint state, then replay the matching contiguous log suffix.
5. Expose the rebuilt journal state only after the entire selected generation validates.
6. If neither manifest generation is fully recoverable, keep writes blocked and report a specific recovery issue. Never guess a generation, merge unrelated segments, or discard a damaged suffix automatically.

## Compatibility and migration

The existing single-file journal remains format version 1 and must continue to recover unchanged. Introducing checkpoint generations requires a new store/format version and explicit migration tooling. Migration must first validate the entire v1 history, produce and verify a checkpoint, publish a manifest using the protocol above, and retain the original v1 file until the new generation has been independently reopened and verified. Rollback must remain possible without rewriting the v1 source.

## Required tests for durable generation implementation

- Empty journal checkpoint and first post-checkpoint append.
- Checkpoint with active, aborted, activated and reconciliation-required transfers.
- Preservation of transfer-ID tombstones and rejection of cross-region ID reuse after restart.
- Exact continuation at `S + 1`, including sequence boundary/overflow cases.
- Corrupt checksum, unsupported version, duplicate identity, malformed count/length and trailing-byte rejection.
- Crash/fault injection after every publication step, proving recovery chooses either the old complete generation or the new complete generation.
- Atomic manifest replacement and directory-flush behavior on supported Windows and POSIX filesystems.
- Concurrent append exclusion during checkpoint capture and publication.
- v1 migration, reopen verification, and rollback to the untouched v1 journal.
- Disk-full, permission, short-write, flush-failure and indeterminate-outcome handling.

## Implementation status

The checkpoint capture API, canonical checkpoint codec, checkpoint-plus-suffix recovery, create-only filesystem checkpoint and log-segment generation stores, a fixed-size versioned manifest codec, an active/previous manifest file store, and manifest-driven generation recovery are implemented. The generation store verifies temporary-file contents before publication and refuses to replace an existing generation. The manifest codec binds checkpoint/log generation IDs, base sequence, and content digests. The manifest store writes and verifies a temporary 64-byte manifest, preserves the prior active bytes as the previous candidate, then atomically replaces the active pathname. Candidate loading returns valid active then previous manifests and permits fallback when active is corrupt or missing. Generation recovery validates referenced checkpoint/log files against manifest digests. The initial generation primitives have since been integrated by a rotation coordinator. A separate mutable active-segment store and journal-store adapter append records to the manifest-selected generation; rotation serializes with append transactions, publishes immutable checkpoint and sealed-boundary data before the manifest commit point, then switches the live writer and re-anchors the journal at the checkpoint. An indeterminate publication or post-commit switch failure fences further appends until manifest-backed recovery reconciles the committed generation. Recovery validates active and previous manifests, checkpoints, sealed segments, and generation-specific mutable suffixes before replacing live state. The original single-file v1 migration and generation garbage collection remain unimplemented. Windows durability relies on flushed file handles and MoveFileExW with MOVEFILE_WRITE_THROUGH, while POSIX additionally fsyncs containing directories.

A manifest-driven recovery coordinator tries active then previous manifests. For each candidate it loads the exact checkpoint, sealed segment, and generation-specific mutable active segment, verifies identities and digests, and replays the validated suffix into a temporary journal. The live journal is replaced only after full candidate validation; failure of every candidate leaves its prior in-memory state unchanged. Recovery requires the shared exclusive journal/recovery lock and takes the lock's process-local transaction guard for the complete operation.

An immutable DWHL segment store now writes `log-segment-<generation>.dwhl` through a uniquely created temporary file, flushes and reads it back, then publishes without replacing an existing generation. Loading requires the expected generation, checkpoint base sequence, and manifest digest; it validates the complete segment before changing the output object. This immutable store remains a file primitive: it does not append records or select manifests. Mutable appends are handled by the separate active-segment store and adapter, while the rotation coordinator owns publication ordering and recovery integration.

### Publication API enforcement

Checkpoint and log-segment generation stores require the caller to hold the same exclusive `FileRegionHandoffJournalCoordinationLock` used by manifest publication and generation recovery. A publication attempt without ownership returns `LockNotHeld` before encoding or filesystem access. This enforces the lock precondition at each durable-generation write boundary; the caller must still hold the lock continuously across journal capture, immutable writes, and manifest publication.

### Indeterminate publisher outcomes

The generation publisher preserves the stores' explicit `Indeterminate` result for checkpoint, log-segment, and manifest publication. An ambiguous write/flush/replace outcome must not be treated as an ordinary retryable stage failure: the caller must stop and perform manifest-driven recovery while holding the journal-wide lock before deciding whether another publication attempt is safe.

Fault-injection tests also assert strict short-circuit behavior: an indeterminate checkpoint prevents segment and manifest calls; an indeterminate segment prevents manifest publication. An indeterminate manifest is returned only after the immutable checkpoint and segment stages have completed.

## Consequences

- Compaction can remove historical transition records while retaining the latest state and identity tombstones for every transfer.
- The checkpoint and manifest become part of the durable recovery protocol and need independent versioning, integrity checks, backup and operational monitoring.
- The number of retained transfer identities still grows unless a separately reviewed ID-retention policy is introduced.
- Automatic generation garbage collection and migration from the legacy v1 journal are not implemented by this ADR.


### Journal append coordination boundary

The file-backed journal append API requires the same journal-wide coordination lock used by checkpoint/segment publication, manifest publication and generation recovery. It rejects an append with `LockNotHeld` before opening or modifying the journal file when the caller does not own that lock. In-memory stores remain usable without a filesystem lock for deterministic state-machine tests. The transaction owner is responsible for holding one lock instance continuously across the complete append/checkpoint/manifest/recovery transaction; store-local file locks do not replace it.

The handoff coordinator also rejects `source_epoch == UINT64_MAX` before writing the `Begun` journal event. The migration layer cannot advance that epoch, so treating it as an ordinary begun transfer would create avoidable terminal/reconciliation journal traffic. The regression verifies rejection leaves the coordinator idle and performs no journal append.


### Recovery result identifies the manifest slot, not candidate position

Candidate loading can skip a missing or invalid active manifest. The recovery result therefore tracks how many valid candidates came from the active slot and classifies a recovery from a previous-only candidate as `RecoveredPrevious`, even when it is the first element in the candidate vector.


### Checkpoint capture lock precondition

Checkpoint capture now takes the journal store and a reference to the journal-wide coordination lock. It returns no checkpoint unless the lock is owned, then refreshes the journal by fully recovering the durable store while that lock is held before copying checkpoint state. This prevents a process with a stale in-memory cache from omitting records appended by another process since its last recovery. This is the same cross-process lock used for durable append, immutable generation publication, manifest publication and recovery. The journal owner thread must additionally quiesce its own in-process appends while copying the checkpoint state; the file lock does not replace local thread synchronization.


### Rotation coordinator and mutable active-segment integration

The generation protocol now has an end-to-end coordinator. It captures the current journal under the shared lock and process-local transaction gate, creates and validates a new mutable DWHL segment, publishes the checkpoint and immutable empty boundary segment, commits the manifest, then switches the active writer and re-anchors the journal at the checkpoint. Appends through the same lock instance are serialized behind rotation. If publication acknowledgement or the post-commit switch is indeterminate, the journal is fenced and can only be reconciled through manifest-backed active-generation recovery. The active mutable segment is distinct from the immutable sealed boundary segment; it carries the post-checkpoint suffix and is resolved by manifest log-generation identity during recovery.

The legacy v1 single-file journal remains readable and is migrated non-destructively by the one-way migration coordinator. Immutable generation garbage collection is implemented as a separate, explicit maintenance pass; operators must still retain the active and previous manifest generations and their referenced files.


### Generation garbage collection safety contract

Generation GC is a separate maintenance transaction, never part of rotation or recovery. It must hold the same exclusive cross-process journal lock and the process-local transaction gate for the entire inventory, validation, and deletion pass. Before deleting anything it must load the active manifest from its active slot and require that slot to be present and valid. The previous slot may be absent, but if present it must also be valid; any malformed manifest, unreadable file, or ambiguous filesystem result aborts the pass without deletion. This is intentionally stricter than recovery, which may skip a corrupt candidate and fall back.

For every retained manifest, GC must load and validate its exact checkpoint and immutable sealed segment, including generation, base-sequence, codec, and manifest digest. A missing or corrupt referenced file aborts GC; maintenance must not destroy further recovery evidence when either retained generation is already incomplete. The protected set is the union of checkpoint and immutable segment generation IDs referenced by the active and previous manifests. Only explicitly inventoried immutable checkpoint and sealed-segment files outside that protected set are eligible for deletion. Generation IDs must be parsed from exact canonical filenames; temporary files, unknown files, mutable active-segment files, the legacy v1 journal, and manifests are never candidates for this pass.

Deletion is idempotent and serialized under the journal lock. Each file removal must be relative to the store's pinned, no-follow directory handle, reject non-regular objects, and flush the containing directory on POSIX. If any removal or durability confirmation is ambiguous, GC stops immediately and reports an indeterminate result. Already removed unreferenced files need not be restored; active and previous recovery generations remain untouched. A later pass may retry the remaining inventory. No automatic age-based deletion of temporary files is implied.

The initial GC API should support a dry-run plan and explicit bounded candidate inventory. It must report protected and eligible generation IDs before deletion; a caller must not be able to request removal of a generation named by either retained manifest. Tests must cover active/previous retention, shared references, corrupt/missing referenced files, malformed manifests, symlink/non-regular candidates, partial deletion followed by retry, and concurrent append/rotation exclusion. Mutable active-segment retention is deliberately out of scope because its paths are resolver-owned and are not represented by the immutable generation stores.


### Implemented immutable generation garbage collection and platform guarantees

The maintenance API now enumerates only exact canonical immutable checkpoint and sealed-segment filenames, validates the active manifest and the optional previous manifest without recovery-style fallback, and verifies every referenced checkpoint and sealed segment before deletion. It protects the union of active and previous references and removes only inventoried unreferenced immutable generations. The API holds the shared journal lock and process-local transaction gate across inventory, validation, and deletion. It never targets manifests, temporary files, mutable active segments, legacy v1 files, or unknown filenames. Partial deletion returns `Indeterminate`; the completion plan is published only after every candidate has completed successfully, so callers must re-inventory and re-plan after an indeterminate result.

On POSIX, deletion is directory-relative through no-follow handles, validates the opened regular file against the current directory entry, unlinks it, and calls `fsync` on the containing directory. A successful result therefore includes the directory-flush confirmation. On Windows, deletion opens the target with `FILE_FLAG_OPEN_REPARSE_POINT`, rejects reparse points and directories, sets delete disposition on the opened file handle, and requires `CloseHandle` to succeed. Windows does not expose an equivalent portable parent-directory flush in this implementation. A successful Windows result means the OS accepted the handle-based deletion request and the handle closed; it does **not** claim that the directory metadata is guaranteed to survive sudden power loss. If setting disposition or closing the handle fails, the pass stops with `Indeterminate`.

The lock protects against cooperating journal processes. POSIX deletion is relative to an opened directory handle, but its final identity check and `unlinkat` are not an atomic compare-and-unlink operation; an untrusted process that ignores the lock and can replace directory entries concurrently is outside the threat model. Windows currently resolves the target through a pathname rather than a pinned parent-directory handle, so an untrusted process able to replace or redirect the directory path outside the lock is also outside the threat model. The implementation therefore requires generation directories and their parent paths to be writable only by trusted service principals that honor the coordination protocol. No age-based cleanup of temporary or unknown files is performed.
