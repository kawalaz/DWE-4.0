## Region-epoch-scoped application control

Replication application ACK and resync messages now support a region authority scope.
The legacy DWRA v1 control frame remains the 14-byte unscoped form for ordinary
session replication. Region streams use DWRA v2, which carries the region ID and
ownership epoch alongside the sequence. A receiver created for a region stamps both
fields onto every ACK and resync request.

A region-scoped server must call
`ReplicationSessionCoordinator::set_client_scope(client, region, ownership_epoch)`
after registering the authenticated client and before sending that epoch's first
snapshot. Changing the scope resets the ACK tracker baseline, forces the region replication
manager to build a fresh snapshot, and discards any pending old-scope batch or send
timer. The tracker rejects controls whose region or epoch does not match the current
scope, including delayed ACKs and resync requests from the previous owner.
For a given region, scope epochs cannot be rolled backwards.

This closes the same-sequence ambiguity that existed when a new owner restarted its
region-local replication sequence at one: an old owner's ACK for sequence one can no
longer acknowledge the successor's sequence-one snapshot. Hosts still need to bind
each client/region stream to the correct coordinator and authoritative epoch; the
repository does not yet provide a complete production host orchestration layer for
that wiring. DWEP session authentication remains required and is independent of this
application-level epoch fence.

### Server-coordinated resync over loopback UDP

The replication transport integration test now exercises the complete application
resync exchange over the authenticated loopback UDP session: after an established
snapshot and delta baseline, the client sends a Control-channel `ResyncRequest`,
the server-side `ReplicationSessionCoordinator` replaces the pending delivery with
a fresh snapshot, and the client applies that snapshot. The test then injects a delayed
pre-resync delta and verifies that it cannot roll back the receiver's sequence baseline
or mutate the client world. After the replacement snapshot is application-ACKed, the
server sends the next contiguous delta and the client applies it successfully.

This verifies the coordinator, Control-channel request handling, reliable-ordered
WorldSync delivery, and receiver baseline behavior together in a loopback integration
fixture. It remains an in-process server/client test: it does not establish production
host wiring, cross-process authority persistence, or durable exactly-once delivery.

## Inter-server handoff transport (0.9.0)

`RegionHandoffWire.h` defines the DWHT v1 application envelope for region handoff control traffic. It carries a transfer ID, authenticated sender/target server identities, region ID, source ownership epoch, message sequence and a strictly bounded kind-specific payload. Supported messages are Manifest, SnapshotChunk, FinalDelta, Ack, Nack, Abort and Status. The codec rejects unknown versions/kinds, non-zero reserved flags, zero identities/epochs/sequences, inconsistent lengths, malformed fixed-width control payloads, out-of-range chunk indexes and frames exceeding the DWEP application-message limit.

`RegionHandoffPeerDirectory` maps sessions to server identities only through `IAuthenticatedServerTransport`. The directory no longer exposes a public method that accepts an arbitrary `ServerID`. The transport adapter must supply a verified identity for the exact session; missing or mismatched evidence is rejected. The contract requires a future mTLS/equivalent adapter to validate trust roots, certificate-to-server identity binding, client-auth usage and the deployment's expiry/revocation/rotation policy.

The current DWEP UDP `Server` does not implement `IAuthenticatedServerTransport`, so it cannot bind a handoff peer and must fail closed. DWEP's packet authentication and the player `IAuthenticator` are not mutual server authentication. This milestone defines the boundary and tests its fail-closed behavior; it does not yet provide a production mTLS transport.

The current DWEP handshake/session layer authenticates packets with a session key, but its built-in login authenticator is player-oriented and does not establish mutual server identity. Therefore this milestone does not claim mutual TLS, encryption, server credential issuance/rotation, durable ACK state, exactly-once processing across crashes, distributed consensus or automatic failover. Application ACKs must be emitted only after the receiving host has durably or atomically staged the acknowledged operation; the current codec does not persist that state. Network receive handlers must decode and validate messages, then enqueue coordinator events onto the serialized world/control-plane thread rather than mutating world state from the socket callback.

# World Replication Core 0.7.0

This milestone adds a bounded, staged region-state handoff primitive on top of the existing DWRP replication and 0.6.1 region migration control plane.

## Ordered server-side authority publication

`queue_region_authority_update()` admits DWLU into the same bounded per-client `ReplicationOutbox` used by region snapshots. The host must enqueue the authority update and the successor's first snapshot on the same serialized world thread, using the same `ReplicationPriority` lane; FIFO ordering within that lane then preserves DWLU-before-snapshot when the outbox is later flushed to reliable-ordered `WorldSync`. Do not mix direct `Server::send` publication with deferred outbox publication for the same handoff stream. The queue helper still relies on the host to commit the durable lease first and enumerate interested clients. The unit test verifies both packets and their order in the outbox; this is not yet a production host orchestration loop or a real-network end-to-end migration test.

## Region state handoff (0.7.0)

`RegionStateTransfer.h` defines a versioned binary snapshot payload for one region. A source snapshot carries the region, source server, source ownership epoch and monotonic transfer sequence. Each entity record contains its stable ID, type, lifecycle, revision, transform, world/region/sector/cell identity. Process-local `EntityHandle` values are intentionally not transferred.

`EntityRegistry::snapshot_region` exports a deterministic ID-sorted copy of the region's entities. `make_region_state_transfer` validates entity identity, duplicate IDs, enum ranges, finite transforms and configured entity/payload/chunk limits before splitting the encoded payload into bounded chunks.

The receiver is bound to one local target, expected source and exact source epoch. It rejects wrong targets, stale epochs, replayed sequences and invalid manifests. Chunks may arrive out of order; identical duplicates are idempotent and conflicting duplicates abort the staged transfer. The receiver enforces byte/chunk/entity caps and an expiry deadline. It does not expose partial state. Only after every chunk arrives and the complete payload passes checksum and schema validation does `activate(callback)` offer the snapshot to the host. The callback must atomically install it; if it returns false, the complete snapshot remains staged for retry. The receiver advances its sequence only after callback success.

The payload checksum is FNV-1a for accidental corruption detection only. It is not cryptographic authentication. Carry transfer chunks over an authenticated server-to-server channel and bind the manifest to the authenticated peer; do not treat the checksum as a security boundary.

This milestone provides serialization, bounded chunk staging and an atomic host activation hook. It does **not** yet move bytes between processes, freeze source simulation, coordinate final authority commit, persist transfer state, recover after process crashes, or atomically replace an entity registry on its own. The host must:
1. stage a migration through `RegionMigrationCoordinator`;
2. capture and send a snapshot while the source remains authoritative;
3. import it into isolated target staging through the activation callback;
4. freeze source writes and send a final catch-up snapshot/delta before commit;
5. fence the source with the next ownership epoch, then enable target simulation;
6. resume or abort safely if any earlier step fails.

The current registry and migration coordinator remain in-process, single-threaded primitives. Production multi-process operation still requires authenticated transport, durable ownership leases, cross-server recovery and a distributed fencing/consensus strategy.

## Coordinated region migration (0.6.1)

`RegionMigrationCoordinator.h` binds the in-process `RegionAuthority` lease to `WorldRegionDirectory` routing. Use the coordinator for assignment and ownership changes rather than mutating either component independently. Assignment creates the authority lease first and publishes the matching directory entry. Migration staging verifies both records have the expected source owner and epoch, then marks the route Migrating while the source retains authority.

The host is responsible for preparing and freezing region state before calling `commit_migration`. Commit preflights the authority's expected owner/epoch, the exact next epoch, and directory target availability before transferring the authority lease. It then publishes the same owner/epoch in the directory. A target that becomes Offline before commit blocks the transfer; a target already reserved while Online may transition to Draining and complete the handoff. Old-owner checks must include the epoch: `is_authority(region, server, epoch)` rejects stale owners after transfer.

All coordinator, authority and directory calls must be serialized on the host's world/control-plane thread. The preflight/commit sequence is not thread-safe against concurrent external mutation, and it is not a distributed atomic transaction.

## Fair multi-client dispatch (0.5.9)

`ReplicationOutbox::dispatch_all` visits configured clients in stable round-robin order, with independent per-client packet budgets and a total dispatch budget. If a transport rejects a packet, that client's current turn stops and its packet remains queued; the scheduler still visits the other clients. The cursor advances across calls so the lowest client ID does not permanently receive first service. The host should use this entry point when it wants the outbox itself to provide fair multi-client dispatch rather than manually calling `dispatch` for each client.

## Per-client backpressure and telemetry (0.5.8)

`ReplicationOutbox::configure` can attach a `ReplicationLoadMetrics` instance to a client. Successful atomic enqueue operations add packet count/bytes to that client's backlog; successful transport dispatch removes them. A transport rejection increments retry telemetry and leaves the packet queued without spending byte tokens. Removing the outbox client also removes its attached metrics entry. Each client retains an independent queue, byte cap, token bucket and scheduler cursor, so a blocked or rate-limited client does not prevent the host from dispatching another client. The host still needs to call `dispatch` per client and serialize access to the shared metrics object. `set_slow_client_backpressure` optionally rejects new Normal/Low batches for a client classified as slow while continuing to admit Critical/High batches. This is admission backpressure, not packet dropping: rejected batches remain the caller's responsibility to reschedule.

## Sustained replication workload and telemetry (0.5.7)

The dedicated UDP load generator accepts --ticks N (default 10). After the initial Snapshot it updates a bounded set of entities and sends one Delta per tick. The next tick starts only after all connected receivers have applied the previous batch, so this measures sustained sequential replication progress over real loopback UDP sockets. Example: dwe_replication_loadgen --clients 500 --entities 256 --ticks 100 --timeout 30.

ReplicationLoadMetrics is a single-threaded, per-client telemetry primitive intended to be called from the serialized world/network tick. It tracks queued batch count/bytes, sent and acknowledged batches, outstanding sends, retry and ACK-timeout counters, and last/max/EWMA application ACK latency. Slow-client classification is configurable by queue depth, queued bytes, EWMA ACK latency and consecutive ACK timeouts. The load generator currently exercises the send/apply latency path and reports the slow-client count and maximum ACK EWMA; it does not yet simulate WAN congestion, attribute DWEP retransmissions, or sample process CPU. The outbox now feeds queue and transport-rejection telemetry when configured with the metrics object.

## Identity and world layout

IDs are strongly typed 64-bit values. `EntityHandle` carries an index and generation for systems that later add slot reuse; `EntityID` is the stable network/gameplay identity. `WorldGrid` maps world-space positions to integer cell coordinates and a stable cell key. The current entity registry stores world and region identity; sector/cell fields are reserved for world partition assignment.

## Multi-server region directory (0.6.0)

`WorldRegionDirectory.h` adds a control-plane lookup from `RegionID` to the current `ServerID`, ownership epoch and route status. Servers are explicitly registered and may be Online, Draining or Offline. Only Online servers can receive new region assignments or become migration targets. An Offline owner resolves as Unavailable; the directory does not guess a replacement owner.

The directory mirrors the lease maintained by `RegionAuthority`; it does not replace that authority. A caller first stages a route with `begin_migration`, while the old owner remains authoritative. The existing `RegionMigrationCoordinator` continues to run the prepare/freeze/commit/activate state machine. Only after its `RegionAuthority::transfer` succeeds should the host call `commit_migration` with the exact next epoch. Stale source owners, stale epochs, skipped epochs and duplicate commits are rejected. An aborted handoff can restore the route to Active without changing owner or epoch.

This is an in-process directory and explicit API boundary. It does not provide distributed consensus, durable discovery, server heartbeats, automatic failover, state serialization/transfer, inter-server authentication or packet forwarding. Those are separate services required before production multi-server operation.

## Region authority

`RegionAuthority` permits one owner per region. Initial assignment is rejected if a different owner already exists. Ownership changes require an explicit transfer naming the expected current owner and increment the lease epoch. This is a local authority table, not distributed consensus or failover; production ownership migration must fence stale owners using the epoch at the server boundary.

## Replication and interest

`SpatialHashGrid` indexes entity positions by fixed-size 3D cells and performs exact spherical distance filtering after bucket lookup. `ReplicationManager` maintains a known-entity revision set per client. The first build is a snapshot; later builds contain changed/new entities and despawn IDs for entities that leave the client's interest set. A state revision must increase whenever replicated state changes.

`estimated_bytes` is an accounting estimate, not serialized wire size. The DWRP codec applies transform quantization and varint encoding, chunks logical batches to the DWEP application limit, and the per-client outbox applies weighted priority scheduling and byte budgets.

## Benchmark

Run `dwe_replication_loadgen --clients N --entities M --timeout SEC`. This executable starts a real loopback UDP server and the requested number of real UDP client sockets in one process. It performs the DWEP handshake, builds and encodes DWRP Snapshot and Delta batches, sends the chunks through reliable-ordered WorldSync, receives and assembles them with one `ReplicationClientReceiver` per authenticated session, and measures delivery latency. Output includes DWRP payload bytes/chunks, payload throughput, p50/p95/p99 end-to-end batch latency, applied-client count and server transport counters. This is a loopback throughput/latency benchmark; it is not an internet-path benchmark, does not measure process CPU directly and does not model geographically distributed clients.

## Application acknowledgements and resynchronization (0.5.5)

`ReplicationControl.h` defines a fixed 14-byte DWRP control payload (`DWRA`, version, kind, 64-bit sequence). `Acknowledgement` means the client application has atomically applied a complete logical batch; it is deliberately separate from DWEP's transport-level reliable delivery. `ResyncRequest` asks the server to send a fresh snapshot when the client cannot continue from its current sequence. These control payloads should be carried on the authenticated reliable-ordered `Control` channel, not mixed into entity snapshot records.

`ReplicationAckTracker` tracks highest sent and highest application-acknowledged sequences per client. It rejects acknowledgements for unsent future sequences and backwards acknowledgements, and keeps a client snapshot-required until the latest sent snapshot is acknowledged. Resync requests must advance beyond the last acknowledged sequence and may request at most the next unsent sequence; accepted requests mark the client snapshot-required again. `ReplicationClientReceiver::acknowledgement()` returns an ACK only after the application callback succeeds. `take_resync_request()` emits the next expected sequence once after a detected gap or failed atomic apply. `process_replication_control()` validates the authenticated `Control` channel and dispatches ACK/resync payloads into the tracker; the caller must first map the authenticated session to its `ClientID`, then schedule a replacement snapshot when `snapshot_required()` is true. The helper does not trust a client-supplied ID and does not itself send the replacement snapshot.

## Automatic server-side recovery (0.5.6)

`ReplicationSessionCoordinator` owns the mapping from authenticated DWEP session IDs to server-assigned `ClientID` values. It processes application control messages using that mapping; the client never supplies the identity used to update server replication state.

The coordinator permits at most one logical batch to remain unacknowledged per client. It will not send another Delta until the preceding batch has been applied and acknowledged by the client application. A Resync request invalidates the client's replication baseline while preserving its monotonically increasing sequence, builds and sends a replacement Snapshot, and keeps Delta delivery gated until the new Snapshot is acknowledged. If an application ACK does not arrive before the configured deadline, `poll_timeouts()` performs the same recovery. The host server must call `poll_timeouts()` from its regular tick and remove mappings when authenticated sessions close.

`ReplicationManager::force_snapshot()` clears only the client's known-entity baseline; it does not reset sequence numbers. The coordinator and manager are currently single-threaded application primitives and must be called from the server's serialized world/network tick (or protected by the host's synchronization strategy). The ACK deadline measures application-level progress, not transport-level packet delivery.

## Follow-up

1. Connect the load metrics to the bounded outbox and add loss/retransmission attribution plus repeatable CPU sampling.
2. Add congestion feedback and channel-aware packet budgets instead of relying only on static token buckets.
3. Replace the in-process region migration state machine with a durable cross-server handoff protocol and lease fencing.

## Binary wire format and scheduling (0.5.1)

`ReplicationWire.h` defines a versioned DWRP application payload carried inside existing DWEP v3 `ChannelData`; DWEP's outer authentication and replay protection remain unchanged. The DWRP v2 header carries a full 64-bit batch sequence. Integers use big-endian fixed headers and unsigned varints for entity identifiers, type, revision and zig-zag encoded transform components. Position is quantized to millimetres in signed 32-bit range; velocity to centimetres/second in signed 16-bit range. Out-of-range or non-finite transforms fail encoding instead of silently wrapping.

The encoder splits a logical batch into independently decodable chunks. Every chunk is bounded by `dwe::core::kMaxChannelDataSize` (the DWEP channel application limit), leaving the existing DWEP header, session/channel envelope and authentication trailer to the transport. Chunks carry batch sequence and chunk index/count. `ReplicationChunkAssembler` accepts chunks in any arrival order, validates the 64-bit batch sequence/kind/chunk count, bounds concurrent batches and buffered bytes, and expires incomplete batches. It emits a batch only after all chunks have arrived; identical duplicates are ignored, while conflicting duplicates invalidate the pending batch. `ReplicationClientReceiver` observes when the assembler drops a pending batch during fragment acceptance or timeout and raises a resync request, so invalidated partial state cannot leave the client waiting indefinitely. An assembler instance is session-scoped and must not be shared between peers.

Quantization plus varints is the compression currently implemented; this is not a general-purpose entropy compressor. Snapshot and delta records are encoded with the same schema. The outbox schedules Critical, High, Normal and Low queues with a weighted 8:4:2:1 service cycle and a per-client byte token bucket. Lower-priority traffic therefore receives bounded service even under sustained Critical traffic; packets larger than the currently available token balance are skipped while other eligible queues are considered. `enqueue_batch` admits every chunk or none, and `dispatch` removes a packet and spends tokens only after the transport callback accepts it. A rejected send remains queued for retry. `queue_replication_batch` commits the manager after the bounded outbox has admitted the complete batch; `flush_replication_outbox` later forwards queued packets to reliable-ordered `WorldSync`. The direct `send_replication_batch` path remains available and commits only after all chunks are accepted by DWEP. `ReplicationServerBridge.h` connects DWRP to `Server::send`: it sends all chunks through the authenticated, reliable-ordered `WorldSync` channel and calls `ReplicationManager::commit` only after every chunk has been accepted. It deliberately does not use `Snapshot` for fragmented batches: that channel is UnreliableSequenced, so successive chunks would supersede earlier chunks. If the reliable queue rejects a later chunk, the caller can retry the same batch; already accepted chunks may be resent safely because the assembler recognizes byte-identical duplicates. For the direct bridge the commit point is successful enqueue into DWEP; for the outbox path it is atomic admission into the bounded application queue. Neither is a client application acknowledgement; DWEP handles retransmission after transport acceptance. Callers bypassing the bridge must also use a reliable-ordered channel for fragmented batches. `Snapshot` is suitable only for self-contained, independently recoverable snapshot messages, not a multi-chunk batch.

## Region migration

`RegionMigrationCoordinator` models prepare -> freeze -> commit -> activate. Freeze requires the source owner and current lease epoch. Commit changes the owner through `RegionAuthority::transfer`, incrementing the lease epoch; activation requires the target and new epoch. Stale source epochs cannot freeze or activate. This is an in-process state machine, not a distributed handoff protocol: serializing region state, transferring it, durable coordinator recovery, timeout/rollback policy and cross-server consensus remain required before production migration.

## Authority lease pagination and startup route recovery

`IRegionAuthorityStore::list_leases_after(after_region, limit)` exposes ascending
`RegionID` keyset pagination. The page size must be between 1 and
`kMaxRegionAuthorityPageSize` (1024); invalid limits are rejected. The in-memory
`RegionAuthority` uses an ordered map so each page starts with an upper-bound lookup
and retains at most the requested number of lease records.

`RegionMigrationCoordinator::reconcile_page` reconciles one page into the local
`WorldRegionDirectory`. The caller repeats with `next_after` while `has_more` is
true. The result reports processed/reconciled counts and the exact region IDs rejected
(for example, leases naming a server not registered in this process). A rejected record
does not block later pages. Registered offline owners are preserved and route as
Unavailable until they reconnect.

Pages are bounded but are not a cross-page snapshot. A lease is read at the time its
page is fetched; inserts or ownership changes during a scan may require another scan or
a store-specific change stream to converge. A production backend should implement an
indexed keyset query and document its consistency semantics. This API does not provide
durable world-state recovery, a globally consistent snapshot, or automatic retry of
rejected regions. The host controls page size, scheduling, retry policy and startup
readiness.

## Epoch-fenced region mutation commits

`RegionRoutingAdmissionGate::commit_if_authoritative(region, server, expected_epoch, callback)` rechecks bootstrap readiness, an Active local route, exact owner/epoch, and the current authority-store lease immediately before invoking a synchronous mutation callback. The callback receives the region, server, and expected epoch. It is not invoked for stale epochs, a migrating route, a non-owner, an offline owner, or a failed/incomplete bootstrap. This closes the stale-local-route case where the authority CAS has already moved to another owner but local route reconciliation has not yet run.

This is a host integration primitive, not an automatic hook into entity mutation or persistence. The host must route every authoritative mutation through it. The callback must commit synchronously; queued/deferred work must carry the epoch and revalidate at execution. For a multi-process deployment, a database or durable mutation backend must compare the supplied epoch atomically with the write. A prior lease read followed by an unguarded remote write is still vulnerable to a cross-process time-of-check/time-of-use race; this helper does not create a distributed transaction or consensus protocol.

## Region-serving admission gate

`RegionRoutingAdmissionGate` is the host-facing fail-closed check layered over the startup reconciliation state. It allows a local server to serve a region only after `RegionRoutingBootstrap` reaches `Ready`, and only when the current local route is `Active`, owned by that server, and matches the caller's expected ownership epoch. It rejects pre-start/reconciling/failed bootstrap states, unknown regions, offline owners, migration-in-progress routes, non-owners, and stale/future epochs.

The helper is deliberately an explicit check, not an automatic listener or session hook. The host must invoke it at every region-serving/admission boundary and separately enforce the ownership epoch on every authoritative mutation path; a one-time admission check is not a substitute for fencing in-flight work. The bootstrap's Ready state still means only that the completed lease scan was reconciled locally, not that every owner is online or that the scan was a globally consistent snapshot.

## Region routing startup readiness gate

`RegionRoutingBootstrap.h` drives `RegionMigrationCoordinator::reconcile_page`
with bounded work per host update. Its page size is limited by the authority-store
hard cap; `max_pages_per_advance` bounds how much startup reconciliation runs in
one call so the host can interleave other control-plane work.

The host must keep region-serving admission closed until
`RegionRoutingBootstrapStatus::ready()` becomes true. Ready is published only after
the full keyset scan completes and every lease in the scan has been reconciled.
Unknown/unregistered owners fail the gate; a bounded sample of rejected region IDs
is retained for diagnostics. Authority read failures and malformed/non-progressing
page results also fail closed. Call `start()` to explicitly reset and retry a scan.

Ready means the local routing directory has been rebuilt from the completed scan. It
does not mean all owners are online, does not create world state, and does not imply a
globally consistent cross-page snapshot. Offline owners remain represented as
Unavailable. The host remains responsible for wiring this gate into actual listener,
session and region-work admission; the bootstrap class does not start or stop network
listeners itself.

## Real UDP DWRP replication benchmark

Build Release and run:

```powershell
.\scripts\udp_replication_load_test.ps1
```

The script runs the dedicated `dwe_replication_loadgen` at 128, 500 and 2000 clients (override with `-ClientCounts @(128,500,2000,5000)`). The executable starts its own loopback UDP server and real client sockets, completes authenticated DWEP handshakes, sends DWRP Snapshot and Delta batches through the reliable-ordered WorldSync channel, and verifies application on each client receiver. It reports serialized DWRP payload bytes/chunks, payload MiB/s, p50/p95/p99 batch-delivery latency, applied clients and server packet/byte counters. The benchmark is intentionally loopback-only: it measures local transport and replication overhead, not WAN latency or internet capacity.


## Client-side receive path

`ReplicationClientReceiver.h` is the session-scoped application adapter for the client. The
network layer remains responsible for authenticating packets, replay protection, reliable
ordering and delivering channel messages. The client drains those messages from
`ClientConnection::drain_delivered()` and forwards each message to its receiver instance.
Only `WorldSync` messages are considered. The receiver decodes and assembles DWRP chunks,
rejects zero or already-applied sequences, and requires the first complete batch to be a
snapshot. Later snapshots may reset the replicated state; deltas advance the same monotonic
sequence.

The supplied application callback receives only a complete logical batch and must apply it
atomically. If it returns false, the receiver does not advance its applied sequence; the
caller may request a resync or replay the batch. The receiver is intentionally not coupled
to a particular ECS or entity storage implementation. Construct one receiver per authenticated
session, never share it across clients, and invoke its timeout cleanup regularly.


## Coordinated region handoff (0.8.0)

`RegionHandoffCoordinator.h` joins `RegionStateTransferReceiver` and `RegionMigrationCoordinator` into a host-driven lifecycle:

1. Prepare routing while the source remains authoritative.
2. Receive and validate a snapshot bound to the exact source, target, region and source epoch; the host stages it in an isolated target area.
3. Freeze source mutations through a host callback.
4. Apply concrete DWRP `ReplicationBatch` Delta batches to the isolated target stage. Batch kind is checked and sequence numbers must be contiguous after the snapshot; the host explicitly seals the final sequence.
5. Commit the ownership lease at the next epoch. After this fence, rollback to the old owner is forbidden.
6. Activate the staged target state. Activation can be retried after authority commit; until it succeeds the handoff remains in `AuthorityCommitted`.

Before the authority fence, the host may abort. The directory is returned to the old owner and source unfreeze can be retried if the callback temporarily fails. Callbacks are synchronous and all coordinator calls must run on the serialized world/control-plane thread.

The snapshot-stage and delta callbacks must not publish live target state. The target activation callback must atomically publish the already-staged snapshot plus final deltas. Source freeze must block every mutation path for the region, not merely replication output. These guarantees are responsibilities of the host integration; this library does not own the ECS mutation scheduler.

This is still an in-process orchestration primitive, not a distributed transaction. A production multi-process deployment still needs authenticated server-to-server transport, durable ownership leases, crash recovery, and a distributed fencing/consensus design. A process crash between authority commit and target activation requires external recovery; the old owner must not resume writes.


## Region-scoped entity mutation service

`RegionEntityMutationService.h` provides a concrete host-side path for entity creation, movement and destruction. Every operation first verifies the region's bootstrap readiness, Active local route, owner, expected epoch and live authority lease through `RegionRoutingAdmissionGate::commit_if_authoritative`. It also verifies that an existing entity belongs to the supplied region. Create/update/destroy keep the `EntityRegistry` and `SpatialHashGrid` aligned so the replication interest query sees the committed entity position and no longer sees destroyed entities.

The service is a serialized world-thread primitive: callers must not race it with direct registry, spatial-index, route or authority mutations. The underlying `EntityRegistry` remains a low-level data structure and its raw `create`, `update` and `destroy` methods can still bypass this boundary; production host code must route every authoritative write through this service or an equivalent storage transaction. The callback's epoch is checked against the process's current authority view, but a multi-process persistent backend must still compare the expected epoch atomically with its durable write. This service does not yet gate every replication publisher or provide a cross-process transaction.


## Epoch-gated region replication publication

`ReplicationManager::build_region` creates a region-filtered DWRP batch from the client's spatial interest set. A manager instance must be dedicated to one region so its per-client revision baseline and despawn set cannot mix entities from other regions.

`RegionReplicationServerBridge.h` adds `queue_region_replication_batch`. It rechecks bootstrap readiness, active route, owner and exact live authority epoch immediately before building and atomically admitting the complete encoded batch to the bounded `ReplicationOutbox`. The existing manager commit point remains successful all-chunk outbox admission; a rejected queue does not advance the revision baseline. A stale owner or a region in migration does not build or enqueue a batch.

This is a sender-side host integration boundary. The host must create and retain one region-scoped replication manager per region/client population, call this bridge for authoritative region publication, and serialize it with entity, routing and authority operations. Direct use of `ReplicationManager::build`, `send_replication_batch`, `queue_replication_batch` or raw outbox APIs can still bypass the region gate. This does not yet add an ownership-epoch field to the DWRP wire format or validate region epochs at a receiving server; queued packets already admitted before a lease transfer require a separate receiver/forwarder fencing policy.


## Epoch-fenced region replication receive path

`RegionReplicationClientReceiver.h` wraps the session-scoped DWRP receiver with the
DWRE region/ownership-epoch envelope. For every delivered `WorldSync` message, the
host must call `accept()` on the serialized client/world consumer thread. The wrapper
validates the authenticated session, channel, region and exact currently authorized
epoch before copying the inner DWRP chunk into the assembler. Wrong-region and stale-
epoch packets are rejected before they can consume assembler capacity or reach the
world apply callback.

When the host receives a trusted authority/lease update, it must call
`update_authority(region, epoch)` on that same serialized consumer thread before
processing packets for the new assignment. This clears incomplete old-epoch chunks
and resets the DWRP sequence baseline, requiring a fresh snapshot from the new owner.
The wrapper is deliberately not internally synchronized; concurrent authority updates
and packet acceptance are unsupported.

`tests/integration/RegionReplicationTransportTests.cpp` exercises the full loopback
UDP path with an authenticated DWEP session, reliable-ordered `WorldSync`, DWRE
envelopes and the region receiver. It verifies stale epoch and wrong-region rejection,
then an authority change followed by rejection of the old epoch and successful
initialization from the new owner's snapshot.

This is receive-path integration coverage and a host-facing adapter, not an automatic
hook inside `ClientConnection`: the application still owns the drain/dispatch loop,
must source region/epoch from its trusted lease or routing authority, and must apply
complete batches atomically. No production game host currently owns this loop in the
repository. The DWRE envelope is not authentication; DWEP packet authentication
protects this client transport hop. A multi-hop forwarding path must preserve the
envelope and independently authenticate each transport peer.
## Region replication client dispatcher

`RegionReplicationClientDispatcher.h` is the host-facing drain/dispatch adapter for one
region replication stream. It drains `ClientConnection::drain_delivered()`, routes
`WorldSync` messages through `RegionReplicationClientReceiver`, applies complete batches
through the caller's atomic apply callback, and queues application ACK or resync control
messages on `Control`.

Messages on other channels are returned in `RegionReplicationDispatchResult::unhandled_messages`;
the host must continue dispatching them to gameplay, inventory, combat and other handlers.
Control messages refused by the client send queue are retained and can be retried with
`flush_pending_control()`. The host should call `expire()` regularly to release incomplete
chunk assemblies, and can call `flush_pending_control()` on later updates after transient
send-queue pressure.

`dispatch()`, `update_authority()` and `expire()` are not internally synchronized. The
host must invoke them on the same serialized client/world consumer thread and provide
the current region/epoch only from trusted authority or lease state. The dispatcher does
not discover leases, subscribe to authority changes, own the client connection, or apply
batches itself. The application callback remains responsible for an atomic world-state
commit. The integration test `dwe_region_replication_client_dispatcher_tests` exercises
snapshot application, application ACK delivery, initial-delta resync, wrong-region
rejection and authority epoch reset over the authenticated loopback transport.


## Ordered client region authority updates (DWLU v1)

`RegionAuthorityUpdate.h` defines a compact DWLU v1 message containing a region ID and
a non-zero ownership epoch. The server sends this message on the same reliable-ordered
`WorldSync` channel as DWRE-wrapped snapshots and deltas. Keeping the lease update and
replication data on one ordered channel is intentional: separate `Control` and
`WorldSync` channels do not provide a cross-channel ordering guarantee.

`RegionReplicationClientDispatcher` recognizes DWLU before attempting DWRE decoding.
It accepts only updates for its configured region and only strictly newer epochs;
duplicates are ignored and stale, malformed or wrong-region updates are rejected.
Applying a newer epoch resets incomplete assemblies, pending ACK/resync state and the
DWRP sequence baseline. The next accepted batch must therefore be a fresh snapshot.
Old-epoch packets queued after the update are rejected before reaching the world callback.

DWLU is not an independent authentication mechanism. The host must send it only after
the region authority has committed the new lease and over the authenticated client
session. The server-side host remains responsible for ensuring that the update and all
subsequent new-owner replication are enqueued in the correct order. The dispatcher
serializes processing on the same consumer thread and does not discover or verify the
durable lease itself. A missed update requires reconnect/bootstrap or another trusted
resynchronization path; a client must not infer ownership from an arbitrary epoch value.
The loopback dispatcher integration test covers update -> stale old-epoch snapshot ->
new-epoch snapshot ordering.


## Server-side DWLU publication

`RegionReplicationServerBridge.h` exposes `send_region_authority_update()` and the
testable `publish_region_authority_update()` admission helper. Publication is fenced
through `RegionRoutingAdmissionGate`: the local server must still be the active owner
at the exact committed epoch. A former owner therefore cannot announce a lease it no
longer holds. The production adapter sends DWLU on the session's reliable-ordered
`WorldSync` channel.

The host must invoke publication only after the durable authority transfer succeeds,
for each affected client session, and serialize it with that session's replication
producer so the DWLU enqueue precedes all new-owner snapshots/deltas. A successful
send result means queue admission only, not remote delivery or client application.
The helper does not enumerate interested sessions, persist leases, or coordinate
migration itself. The publication unit test verifies that the old owner is fenced and
the new owner can publish the committed epoch.


## Ordered region authority handoff over loopback UDP

The region replication integration test now exercises the client authority transition through a real loopback UDP session. It first applies an epoch-1 snapshot and receives its application ACK, commits the in-process region lease transfer from server 91 to server 92, then queues DWLU(epoch 2) and the successor's fresh snapshot in the same bounded outbox priority lane. The test sends those packets on reliable-ordered `WorldSync`, deliberately places an epoch-1 snapshot after DWLU, and verifies that the dispatcher advances to epoch 2, rejects the stale envelope, and applies the successor snapshot with a reset sequence baseline.

This verifies the client-visible ordering/fencing path and the outbox ordering contract together over the actual UDP session. It does not implement production host orchestration, durable cross-process lease storage, reconnect bootstrap, or crash-safe exactly-once handoff. The lease/coordinator in this test are in-process fixtures. A host must still enumerate affected sessions, commit authority durably before publication, enqueue DWLU and the first successor snapshot on the same serialized world thread and priority lane, and recover clients that miss the authority update through a trusted reconnect/bootstrap or resync path.


## Handoff transport interruption and reconnect recovery

The loopback dispatcher integration test also exercises two outbox failure points.
If transport rejects the successor snapshot after accepting DWLU, the snapshot remains
at the queue head and is delivered unchanged after transport recovery. If transport
rejects the first packet, neither DWLU nor the successor snapshot is consumed; both
remain queued for that session. Retiring a disconnected session removes its outbox,
so its stale queued packets are not transferred to a replacement session.

A replacement authenticated session is initialized from trusted current routing state
and receives a fresh snapshot at the current ownership epoch. It does not replay the
missed DWLU or inherit the old session's outbox. The reconnect test verifies that the
new dispatcher applies the bootstrap snapshot, starts its sequence baseline at 1,
and returns an application ACK.

These tests verify bounded outbox retention/retirement behavior and the client bootstrap
path in loopback/in-process fixtures. They do not prove that a production host detects
all disconnect windows, persists session-to-region subscriptions, sources bootstrap
state from a durable linearizable authority store, or atomically snapshots world state
against concurrent mutations. The host must retire the old session's queues and create
a new dispatcher from trusted lease state; it must never resume an old session's queued
authority or replication packets on a new authenticated session.


## Bounded replication outbox batch admission

`ReplicationOutbox::enqueue_batch()` admits a non-empty packet batch atomically. Every
packet must be non-empty and no larger than the channel payload limit, and the total
queued bytes must remain within the client's configured byte cap. A batch that would
cross the cap, contains an invalid packet, or is empty is rejected without adding any
packet or changing the queued-byte count. A batch whose total size exactly equals the
remaining capacity is accepted. This prevents a fragmented logical replication batch
from being partially retained when the outbox is full.

The unit tests cover exact-capacity admission, one-byte overflow, an overflowing
multi-packet batch, empty batches, empty packets, and oversized packets. These are
local outbox admission tests; they do not establish end-to-end backpressure behavior
for a production host or guarantee that a remote transport will accept admitted data.


## Replication sequence rollback on outbox admission failure

A replication batch reserves a monotonically increasing sequence when it is built.
If bounded outbox admission rejects the complete batch, no packet from that batch is
visible to the client. The publisher therefore releases the most recently allocated
uncommitted sequence before returning the queue-full result. A subsequent build can
retry the same logical state at the expected next sequence instead of creating a gap
that would make an initialized client request a fresh snapshot.

`ReplicationManager::discard_uncommitted()` only rolls back the current tail
reservation and refuses to rewind a committed sequence or an earlier reservation.
Both generic and region-scoped outbox publishers use it for rejected admission (and
encoding failures). This relies on the documented serialized producer/consumer model;
it is not a general concurrent reservation allocator. Direct transport sends that
partially accept chunks still require the receiver's timeout/resync recovery path.

The sequence rollback regression also covers codec failure before outbox admission. If an entity transform cannot be represented by the wire quantization ranges, encoding throws and the publisher releases the tail reservation while leaving the outbox untouched. After the invalid state is corrected, the next snapshot can use the same sequence and be admitted normally. This applies to the queued publisher path; direct transport partial-send failures still require receiver timeout/resync recovery.


## Multiple outstanding replication sequence reservations

ReplicationManager permits more than one batch to be built before earlier batches are committed, but its sequence allocator and revision baseline are owned by one serialized producer thread. discard_uncommitted() may release only the current tail reservation: an older reservation cannot be rewound while a newer one exists. After the tail is discarded, the same sequence can be allocated again; an earlier outstanding batch can still commit, followed by the replacement tail batch.

commit() rejects any sequence at or below the last committed sequence. Thus a newer outstanding batch may complete first, but a later completion of an older batch cannot roll the committed sequence or revision baseline backwards. Duplicate commits are rejected. This is ordering protection, not concurrent thread safety or an out-of-order delivery protocol: callers must serialize build, discard, and commit, and should avoid allowing a newer batch to become visible if an older batch is still expected to be committed first.


## Replication delta retry and client baseline lifecycle

The replication unit tests cover a complete client baseline lifecycle: the first batch is a snapshot, a changed entity is emitted in a delta, and a rejected outbox admission leaves the committed revision baseline unchanged. Retrying rebuilds the same sequence and includes the still-uncommitted entity revision. Once the retry is admitted, an unchanged entity produces no redundant update. Removing an entity produces a despawn delta; after that delta is committed, the despawn is not repeated. Forcing a snapshot invalidates the baseline and causes the next build to emit a fresh snapshot with the next sequence, without restoring entities that no longer exist.

These are ReplicationManager and bounded outbox unit-level guarantees. They do not prove remote client application, packet delivery, or atomic world snapshotting against concurrent mutations. The host must continue to serialize world mutations, build, enqueue, and commit on its replication owner thread.


## Client sequence baseline after same-epoch resynchronization

The client receiver accepts a newer complete snapshot even when it is already
initialized. That snapshot replaces the prior application baseline and advances the
last-applied sequence. Any delayed delta at or below that sequence is rejected, and
normal delta processing resumes only with the next contiguous sequence. The unit
regression covers a gap after an established baseline, a replacement snapshot, a
stale pre-resync delta, and the next valid delta. This protects the receiver's sequence
state; atomic replacement of the host's actual world state remains the responsibility
of the application callback.

## Session coordinator ACK fencing across a region ownership handoff

The loopback replication transport integration test now exercises the server-side
`ReplicationSessionCoordinator::set_client_scope()` transition on an authenticated
client session. The old owner sends an epoch-1 snapshot and leaves its application ACK
outstanding. The coordinator then binds the same client to epoch 2, which resets the
delivery tracker, forces a fresh snapshot, and clears any pending old-scope delivery
state. The client applies the successor snapshot and then submits the delayed epoch-1
ACK over the real Control channel. The coordinator rejects it, keeps the successor
snapshot unacknowledged, and refuses to send a delta. Only the epoch-2 ACK releases
the delivery gate and permits the next contiguous delta.

This verifies the coordinator's session-to-client identity lookup, scoped control
codec, epoch validation, delivery reset, and ACK-gated successor publication together
over loopback UDP. It remains an in-process integration fixture: production host
orchestration must call `set_client_scope(client, region, ownership_epoch)` for each
authenticated session before publishing the successor snapshot, and must serialize
that call with the session's replication producer. The test does not provide durable
cross-process authority storage or prove that every production host invokes the API.
## Retryable host hook after authority commit

`RegionHandoffCoordinator::commit_authority()` accepts an optional
`AuthorityCommittedFn(region, new_owner, new_epoch)` callback. The authority lease
and route are committed first; the callback then gives the serialized host a place
to rebind every interested client's `ReplicationSessionCoordinator` with
`set_client_scope(client, region, new_epoch)` before the target is activated and
publishes its first snapshot. If any client binding fails, the handoff remains in
`AuthorityCommitted` (the old owner is still fenced) and the host can retry the
callback. A successful callback is remembered and is not run again on repeated
commit calls. Target activation is rejected until this callback succeeds, preventing
the new owner from publishing its first snapshot while client ACK scopes still point
to the old epoch. Hosts must make the callback idempotent because some clients may have
been rebound before another client's binding fails.

This is a host integration seam, not automatic client discovery: the host must
maintain the region-to-interested-client mapping and invoke `set_client_scope` for
each relevant client. The callback runs synchronously on the serialized handoff
thread; it must not block on network delivery or mutate world state from an I/O thread.

## Region handoff callback integrated with a live replication session

The `ReplicationTransportTests.cpp` loopback fixture now drives the epoch transition through `RegionHandoffCoordinator::commit_authority()`. It stages a region snapshot, freezes the source, seals the final catch-up sequence and commits the in-process authority lease. The coordinator callback then calls `ReplicationSessionCoordinator::set_client_scope()` for the authenticated client session.

The first callback attempt deliberately returns failure after rebinding that session, simulating a later interested client failing. Target activation remains blocked. Retrying the callback succeeds because setting the same region/epoch scope is idempotent; only then can the target activate and send its successor snapshot. The existing loopback assertions then verify that a delayed epoch-1 ACK is rejected, the epoch-2 snapshot remains gated until its own ACK, and the next contiguous delta is applied.

This test now covers the handoff coordinator-to-session-coordinator seam together with the real authenticated client transport. It remains an in-process fixture with one registered client. Production code must still enumerate all interested sessions, serialize callback execution with replication producers, commit authority in a durable linearizable store, and atomically publish the staged world state. It is not proof of a complete distributed handoff or production host wiring.


## Bounded region-to-client replication interest registry

`RegionReplicationInterestRegistry` provides the host with a bounded, deterministic index for the active replication scope. Each authenticated client identity is assigned to one region at a time, matching the current `ReplicationSessionCoordinator::set_client_scope()` model. A client cannot silently move regions: the host must explicitly unbind it before binding a replacement scope, typically as part of its serialized routing/session transition.

The registry enforces global client and per-region capacity limits, returns clients in stable numeric order, and removes empty region entries. `rebind_region()` copies a stable client list before invoking host callbacks, attempts every client even after one failure, and returns false if any binding failed. Retrying is safe when the callback uses the idempotent same-region/epoch operation. The callback remains synchronous and must execute on the host's serialized handoff/replication thread; session authentication and disconnect cleanup remain host responsibilities.

The unit test covers capacity, duplicate and conflicting binds, explicit unbind/reassignment, stable enumeration, partial callback failure and retry. The loopback handoff integration fixture now uses this registry to enumerate the interested session before activating the target. This is a bounded in-memory host helper, not a distributed registry or durable subscription store.


## Stable player-to-region assignment and reconnect lookup

`PlayerRegionAssignmentStore.h` separates a player's durable region subscription from
an ephemeral transport `ClientID` or `SessionId`. It keys assignments by the authenticated
`dwe::network::PlayerId`, which is preserved by the network authentication layer across
new transport sessions. A host can therefore resolve a reconnecting player's region before
creating the new replication scope.

The store contract supports idempotent assignment, compare-and-move using the expected
previous region, compare-and-unassign, reverse lookup, and bounded ascending PlayerId
keyset pagination for region membership. A durable backend must update the player index
and reverse region index in one transaction. Reconnect handling must then resolve the
current region owner and epoch from the authoritative `IRegionAuthorityStore`; this
assignment store intentionally never caches server ownership or lease epochs.

`InMemoryPlayerRegionAssignmentStore` is a bounded deterministic reference/test
implementation only. It is process-local and does not survive restart or synchronize
multiple servers. No production durable backend is included yet. A host must also
rebuild its ephemeral `RegionReplicationInterestRegistry` and call
`ReplicationSessionCoordinator::set_client_scope()` for the newly authenticated
session before sending the fresh snapshot. The new session must not inherit the old
session's queued packets or ACK baseline.


## Player reconnect resolution

`PlayerReconnectResolver` turns an authenticated stable `PlayerId` into a fail-closed
reconnect plan. It requires completed region-routing bootstrap, loads the player's
persisted region assignment, and reads the current route/owner/epoch. It distinguishes
local authority, a remote active owner, migration in progress, an offline/unavailable
owner, missing assignment/route, and local admission denial. A remote plan carries the
current owner and epoch; an unavailable route is never treated as a valid forwarding
target.

The resolver is deliberately read-only. The host still owns transport session creation,
authentication, `RegionReplicationInterestRegistry` binding and
`ReplicationSessionCoordinator::set_client_scope()`. Only after a local-authority plan
may the host bind the new ephemeral client identity to the returned region/epoch and
send a fresh snapshot. A remote-authority plan must be routed to that owner; it must not
start local replication. A migrating or unavailable plan must fail closed/retry.

Unit coverage exercises bootstrap gating, local and remote authority, offline owner,
migration, anonymous/invalid identity and missing player assignment. This is an
orchestration decision helper, not a production reconnect dispatcher or durable store.


## Authenticated player reconnect integration

The replication transport integration test now exercises reconnect from the host's stable
player identity through the live loopback transport. It retires the old authenticated
session, removes its ReplicationSessionCoordinator delivery/ACK state and ephemeral
region-interest binding, then resolves the same PlayerId through the assignment store
and current routing bootstrap. The reconnect receives a fresh transport SessionId and
ClientID, binds that identity to the resolved region and ownership epoch, and receives
a new full snapshot before deltas can resume.

The test also injects an old-session application ACK into the coordinator and an old
WorldSync packet into the new receiver. The former is rejected because the retired
session is no longer registered; the latter is rejected as a wrong-session packet.
The new session's own snapshot ACK is required to release its delivery gate.

This is an in-process loopback integration fixture using the bounded in-memory
assignment store. It does not establish durable assignment recovery across process
restart, production disconnect supervision, cross-process authority consistency, or
automatic remote-owner forwarding. A production host must preserve authenticated
PlayerId in its identity layer, retire old session state, and serialize reconnect
orchestration with replication producers.


The reconnect fixture's ACK must carry the same region and ownership epoch supplied by
its trusted `PlayerReconnectPlan`. `ReplicationClientReceiver` emits an unscoped
sequence-only control; the host must stamp the resolved region/epoch before encoding
the DWRA v2 ACK (or use `RegionReplicationClientReceiver` where region envelopes are
part of the transport). An unscoped ACK is intentionally rejected after
`set_client_scope()` has bound the delivery tracker to an authority epoch.


## Authenticated remote-owner player reconnect control protocol

`PlayerReconnectControlPlaneAdapter` adds a fixed-size DWRC v1 protocol carried by
`ServerControlFrameKind::Reconnect` over the authenticated mTLS control-plane stream.
A reconnect request contains a stable authenticated `PlayerId`, request ID, assigned
region, requesting server, current target owner and ownership epoch. Responses use the
same identity and routing fence with bounded accepted/rejected/retry kinds and reason
codes. The adapter checks every send and receive against the live
`IAuthenticatedServerTransport` identity: outbound requester/local and target/peer
must match, while inbound requester/peer and target/local must match. A stale or
mismatched session identity fails closed.

The codec is deliberately transport-only. It does not authenticate a player on behalf
of the receiving server, mutate region assignments, establish a player session, or
proxy gameplay traffic. The receiving host must independently verify the player's
identity and assignment, re-read the current region owner/epoch from its authoritative
routing store, deduplicate request IDs per authenticated requester, enforce bounded
request lifetime/capacity, and enqueue the decision on its serialized world thread.
The origin must treat queue admission as delivery intent only, not as remote acceptance.
A complete client-session tunnel/proxy and automatic redirect/forwarding path are not
implemented by this protocol milestone.


## Bounded remote-owner player reconnect dispatcher

`PlayerReconnectControlPlaneDispatcher` consumes immutable `ControlPlaneServiceEvent`
records on the serialized control-plane consumer thread. It binds only sessions whose
current authenticated mTLS identity matches the `PeerAuthenticated` event. Reconnect
requests are DWRC v2 only: the dispatcher decodes the signed envelope, requires the
credential claims to match the request, verifies issuer/key/signature and time policy
through the injected trusted verifier, and binds the requester claim to the live mTLS
peer. Unsigned DWRC v1 is rejected on this admission path without downgrade. It then
resolves the stable PlayerId against the current assignment, route, owner and ownership
epoch. A request is queued only when the local server is still the active owner and
the request's region/epoch exactly match the fresh resolver result.

The dispatcher bounds authenticated peer bindings and remembered request IDs. Replay
keys are scoped to the authenticated requester server and request ID, survive transport
session retirement, and expire after a configured TTL. A duplicate is rejected without
being queued again. Queue pressure returns Retry and does not consume the request ID,
so the requester can retry the same logical operation. The enqueue callback
receives the signed credential together with the request and deduplication deadline,
so the world-thread handler can revalidate it before admission and discard work that
outlives the credential or request lifetime. Peer disconnect removes only the ephemeral
session binding. Responses travel in the reverse authenticated direction
while retaining the original requester/target tuple.

The enqueue callback is an admission to a bounded host queue only. It must enqueue
immutable work for the serialized world thread; it must not create a player session or
mutate world state on the control-plane consumer. The world-thread handler must
re-run `PlayerReconnectResolver` immediately before admission, verify the player's
authentication/authorization assertion using the host's trust mechanism, and only
then create the new player session. The host calls `respond(Accepted)` only after
that admission actually succeeds; otherwise it returns Rejected or Retry. mTLS
authenticates the requesting server, not the end player's credentials.

Unit coverage exercises current-owner admission, valid credential forwarding, invalid
signature rejection, unsigned v1 downgrade rejection, stale epoch rejection, replay
suppression across a new transport session, bounded queue rejection/retry, dedup
expiry, reverse-direction response identity and rejection of unbound sessions.
This is a receiver-side control-plane dispatcher, not a gameplay-session proxy,
automatic client redirect, durable cross-process assignment store, or exactly-once
session-creation mechanism. The in-memory resolver fixtures and dedup cache are
process-local; production hosts still need durable/shared assignment and authority
backends plus idempotent world-thread admission.


## World-thread player reconnect admission

`PlayerReconnectWorldThreadAdmission` is the serialized world-thread boundary after
the control-plane dispatcher has placed an immutable request into the host queue. It
does not trust the resolver plan captured by the control-plane consumer: it resolves
the stable PlayerId again, requires the current local owner and exact region/epoch,
checks the request deadline, re-checks the live serving lease through
`RegionRoutingAdmissionGate` immediately before provisioning, then resolves the
route and lease again after the host identity/session boundary and before registering
replication state.

The host-supplied provision callback is a mandatory security boundary. It must
independently validate the delegated end-player identity/authorization and return a
fresh authenticated gameplay `SessionId`, a unique `ClientID`, the player's current
replication position and a finite positive view distance. If it returns Unauthorized or Unavailable it must leave no gameplay
session or admission side effects behind. The server-to-server mTLS
control session is never a gameplay session and must not be registered with
`ReplicationSessionCoordinator`. A provisioner that cannot establish the player
identity or gameplay session must reject or defer admission; it must not infer player
authentication from the requesting server's mTLS identity.

After provisioning, the handler registers the gameplay session with
`ReplicationSessionCoordinator`, applies the current region/ownership epoch before
publication, binds the client in `RegionReplicationInterestRegistry`, and sends a
fresh snapshot. If snapshot transmission is partially accepted by the transport, the
coordinator retains the exact batch for `flush_pending()`; the session remains
admitted but deltas stay gated until the snapshot is applied and ACKed. A snapshot
preparation failure rolls back the interest binding, replication client and provisioned
session. The handler also tracks active stable PlayerIds to reject duplicate admissions
and exposes a world-thread `remove()` path for disconnect cleanup.

The loopback integration test now exercises expiry, stale epoch rejection, delegated
PlayerId mismatch, successful admission, duplicate-active rejection, fresh snapshot
delivery/ACK, and cleanup. This validates local-owner admission orchestration only.
The current DWRC v1 control message carries a stable PlayerId but no signed end-player
credential or gameplay transport handoff. Cross-server production reconnect still
requires a trusted delegated identity assertion and a real gameplay-session redirect
or proxy path; this helper does not implement that network path. A production
multi-process authority backend must also enforce the ownership epoch atomically with
the admission-side durable operation to close cross-process TOCTOU races.


## Delegated player reconnect credential boundary

`PlayerReconnectCredential.h` defines a short-lived, signed assertion for the end-player
identity used during cross-server reconnect. Its canonical signing input is
domain-separated and binds the issuer, key ID, stable PlayerId, target-server audience,
region, reconnect request ID, ownership epoch, issue time and exclusive expiry time.
The verifier applies a short maximum lifetime and bounded clock skew before asking the
host's credential verifier to check the Ed25519-sized signature against its trusted key
registry. Unknown or revoked keys and invalid signatures fail closed.

This is deliberately separate from the DWRC v1 control frame and from the mTLS server
identity. mTLS proves which server sent a request; it does not prove that the server is
authorized to assert a particular end-player identity. The credential verifier is an
injection seam, not a cryptographic implementation: the host must provide vetted
Ed25519 verification, issuer-to-key authorization, key rotation/revocation and bounded
local key lookup. No symmetric secret is shared among gameplay servers, and no raw
player credential is placed into DWRC v1.

The credential primitive is not yet carried by the reconnect wire protocol or enforced
by the dispatcher/admission path. That integration requires a versioned DWRC protocol
change and must preserve compatibility/fail-closed behavior; until then cross-server
reconnect remains incomplete. The policy tests use a deterministic fake verifier and
validate claim binding, expiry, clock skew, lifetime and rejection paths, not real
cryptographic signature verification.


## DWRC v2 signed reconnect envelope

`PlayerReconnectControlPlaneV2.h` adds an explicit v2 request envelope without changing
the fixed-size DWRC v1 codec. V2 carries the delegated credential key ID, all signed
claims and the 64-byte signature. The codec enforces a configurable total frame limit
(default 512 bytes), a bounded key ID, exact lengths, request-only semantics, reserved
field validation and equality between the routing request and the credential claims.
The credential's signed fields include the issuer, stable PlayerId, target audience,
authenticated requester, region, request ID, ownership epoch and validity interval.

V2 is an opt-in codec, not yet a production reconnect rollout. The current dispatcher
still consumes the v1 adapter path and does not yet invoke the credential verifier.
Hosts must not treat a successfully decoded v2 envelope as authenticated until
`verify_player_reconnect_credential` succeeds against a trusted key registry. V1 must
remain explicitly disabled for production reconnect once the dispatcher is switched
to mandatory credentials; no silent fallback/downgrade is permitted. Tests cover
round-trip encoding, claim mismatch, malformed/truncated data and size bounds, but
still use no real signing key or cryptographic implementation.


## Signed credential enforcement at world-thread admission

The world-thread reconnect admission boundary now requires the immutable
`SignedPlayerReconnectCredential` forwarded by the DWRC v2 dispatcher, an injected
`IPlayerReconnectCredentialVerifier`, and an injected Unix-time clock. There is no
unsigned admission overload. Before resolving and committing local authority, the
handler rechecks the credential's exact player, target audience, requester, region,
request ID and ownership epoch claims, validity window, issuer/key status and signature.

The handler verifies the same credential again after the host gameplay-session
provisioner returns and before registering the new session with replication or the
interest registry. This catches credentials that expire while queued or during
provisioning and fails closed if the issuer key is revoked between checks. If the
second verification fails, the provisioned gameplay binding is retired before any
replication registration. The verifier must use bounded local key lookup and vetted
cryptography; it must not perform network I/O on the world thread.

This change enforces the credential boundary in the admission API, but the repository
still needs dedicated tests for queue-time expiry, expiry during provisioning, claim
mismatch and key revocation, plus a two-server end-to-end test. No production Ed25519
verifier/key registry, durable shared authority backend or gameplay redirect/proxy is
provided by this interface.

## Signed DWRC v2 reconnect origin

The origin-side `PlayerReconnectControlPlaneV2Adapter` binds each outbound request
to the currently authenticated mTLS peer, constructs the exact delegated credential
claims (issuer, key ID, player, target audience, requester, region, request ID and
ownership epoch), applies a bounded validity lifetime, and delegates signing to the
host-provided `IPlayerReconnectCredentialSigner`. Only a successfully signed,
strictly bounded DWRC v2 frame is queued. A missing/stale peer, target mismatch,
invalid policy or timestamp, signer failure, or codec rejection fails closed without
queueing. The signer is a protected-key integration seam; this repository does not
claim to implement production Ed25519 key custody or signing. Existing v1 adapter
behavior remains available for legacy response messages; it must not be used as a
fallback for v2 request failures. Unit coverage uses a deterministic fake signer.

### Two-server signed reconnect control integration

`tests/integration/PlayerReconnectTwoServerTests.cpp` connects the origin-side
DWRC v2 signer/adapter to a separate target-side authenticated peer directory and
dispatcher. It verifies the emitted frame, target-side mTLS identity binding,
credential signature/claims, routing resolution and immutable queued work, using
deterministic test signer/verifier implementations. This is a two-server protocol
fixture in one process, not a process-to-process TLS test and not yet the final
gameplay admission/response round trip. The production signer, verifier/key
registry, world-thread host queue and actual mTLS transport remain host integrations.


Repeated Resync requests are idempotent while a replacement Snapshot is in flight. A partially admitted Snapshot is retried using the same logical batch and sequence; once fully sent, duplicate requests do not allocate another Snapshot before the application ACK arrives.
