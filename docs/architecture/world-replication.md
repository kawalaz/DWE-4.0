# World Replication Core 0.5.0

This milestone provides deterministic world/replication primitives, a versioned DWRP codec, a reliable DWEP transport bridge, and a session-scoped client receive adapter. It deliberately preserves DWEP v3 and never sends native C++ structs over the network.

## Identity and world layout

IDs are strongly typed 64-bit values. `EntityHandle` carries an index and generation for systems that later add slot reuse; `EntityID` is the stable network/gameplay identity. `WorldGrid` maps world-space positions to integer cell coordinates and a stable cell key. The current entity registry stores world and region identity; sector/cell fields are reserved for world partition assignment.

## Region authority

`RegionAuthority` permits one owner per region. Initial assignment is rejected if a different owner already exists. Ownership changes require an explicit transfer naming the expected current owner and increment the lease epoch. This is a local authority table, not distributed consensus or failover; production ownership migration must fence stale owners using the epoch at the server boundary.

## Replication and interest

`SpatialHashGrid` indexes entity positions by fixed-size 3D cells and performs exact spherical distance filtering after bucket lookup. `ReplicationManager` maintains a known-entity revision set per client. The first build is a snapshot; later builds contain changed/new entities and despawn IDs for entities that leave the client's interest set. A state revision must increase whenever replicated state changes.

`estimated_bytes` is an accounting estimate, not serialized wire size. The DWRP codec applies transform quantization and varint encoding, chunks logical batches to the DWEP application limit, and the per-client outbox applies weighted priority scheduling and byte budgets.

## Benchmark

Run `dwe_replication_loadgen` (optionally `--entities N`). It creates a synthetic entity world, places clients in a deterministic layout, and performs ten replication rounds for 128, 500 and 2000 clients. It reports generated entity updates, estimated payload bytes, generation rate and wall time. This isolates CPU and interest/revision work; it does not open sockets or measure network throughput. Use the existing `dwe_loadgen --mode udp` separately for transport tests.

## Follow-up

1. Add a bounded, versioned binary codec with explicit integer endianness and quantized position representation.
2. Integrate snapshot/delta messages with `Snapshot` and `WorldSync` channels, respecting the 1200-byte datagram ceiling.
3. Add per-client byte budgets, priority scheduling, congestion feedback and packet-level metrics.
4. Add distributed lease fencing and region migration protocol before multi-server ownership is enabled.
5. Benchmark real UDP sessions at 128/500/2000 connected clients and report server CPU, packet rate, bytes/s and p50/p95 latency.

## Binary wire format and scheduling (0.5.1)

`ReplicationWire.h` defines a versioned DWRP application payload carried inside existing DWEP v3 `ChannelData`; DWEP's outer authentication and replay protection remain unchanged. The DWRP v2 header carries a full 64-bit batch sequence. Integers use big-endian fixed headers and unsigned varints for entity identifiers, type, revision and zig-zag encoded transform components. Position is quantized to millimetres in signed 32-bit range; velocity to centimetres/second in signed 16-bit range. Out-of-range or non-finite transforms fail encoding instead of silently wrapping.

The encoder splits a logical batch into independently decodable chunks. Every chunk is bounded by `dwe::core::kMaxChannelDataSize` (the DWEP channel application limit), leaving the existing DWEP header, session/channel envelope and authentication trailer to the transport. Chunks carry batch sequence and chunk index/count. `ReplicationChunkAssembler` accepts chunks in any arrival order, validates the 64-bit batch sequence/kind/chunk count, bounds concurrent batches and buffered bytes, and expires incomplete batches. It emits a batch only after all chunks have arrived; identical duplicates are ignored, while conflicting duplicates invalidate the pending batch. An assembler instance is session-scoped and must not be shared between peers.

Quantization plus varints is the compression currently implemented; this is not a general-purpose entropy compressor. Snapshot and delta records are encoded with the same schema. The outbox schedules Critical, High, Normal and Low queues with a weighted 8:4:2:1 service cycle and a per-client byte token bucket. Lower-priority traffic therefore receives bounded service even under sustained Critical traffic; packets larger than the currently available token balance are skipped while other eligible queues are considered. `enqueue_batch` admits every chunk or none, and `dispatch` removes a packet and spends tokens only after the transport callback accepts it. A rejected send remains queued for retry. `queue_replication_batch` commits the manager after the bounded outbox has admitted the complete batch; `flush_replication_outbox` later forwards queued packets to reliable-ordered `WorldSync`. The direct `send_replication_batch` path remains available and commits only after all chunks are accepted by DWEP. `ReplicationServerBridge.h` connects DWRP to `Server::send`: it sends all chunks through the authenticated, reliable-ordered `WorldSync` channel and calls `ReplicationManager::commit` only after every chunk has been accepted. It deliberately does not use `Snapshot` for fragmented batches: that channel is UnreliableSequenced, so successive chunks would supersede earlier chunks. If the reliable queue rejects a later chunk, the caller can retry the same batch; already accepted chunks may be resent safely because the assembler recognizes byte-identical duplicates. For the direct bridge the commit point is successful enqueue into DWEP; for the outbox path it is atomic admission into the bounded application queue. Neither is a client application acknowledgement; DWEP handles retransmission after transport acceptance. Callers bypassing the bridge must also use a reliable-ordered channel for fragmented batches. `Snapshot` is suitable only for self-contained, independently recoverable snapshot messages, not a multi-chunk batch.

## Region migration

`RegionMigrationCoordinator` models prepare -> freeze -> commit -> activate. Freeze requires the source owner and current lease epoch. Commit changes the owner through `RegionAuthority::transfer`, incrementing the lease epoch; activation requires the target and new epoch. Stale source epochs cannot freeze or activate. This is an in-process state machine, not a distributed handoff protocol: serializing region state, transferring it, durable coordinator recovery, timeout/rollback policy and cross-server consensus remain required before production migration.

## Real UDP session load test

On Windows, after building Release, run:

```powershell
.\scripts\udp_replication_load_test.ps1
```

The script starts `dwe_server` with capacity for 2200 sessions and runs the existing real-socket `dwe_loadgen --mode udp` against 128, 500 and 2000 clients. It validates real DWEP handshakes, authenticated UDP channel traffic and delivery guarantees. It is a transport/session capacity test, not yet a full replication workload: it does not transmit the new DWRP codec payloads. Server statistics are written to `udp-replication-server.log`; collect OS process CPU separately for server-side CPU measurements.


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
