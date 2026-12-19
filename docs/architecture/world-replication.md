# World Replication Core 0.5.0

This milestone provides deterministic in-process world and replication primitives. It deliberately does not change DWEP v3 or send native C++ structs over the network. A versioned, endian-defined codec and channel integration are the next step.

## Identity and world layout

IDs are strongly typed 64-bit values. `EntityHandle` carries an index and generation for systems that later add slot reuse; `EntityID` is the stable network/gameplay identity. `WorldGrid` maps world-space positions to integer cell coordinates and a stable cell key. The current entity registry stores world and region identity; sector/cell fields are reserved for world partition assignment.

## Region authority

`RegionAuthority` permits one owner per region. Initial assignment is rejected if a different owner already exists. Ownership changes require an explicit transfer naming the expected current owner and increment the lease epoch. This is a local authority table, not distributed consensus or failover; production ownership migration must fence stale owners using the epoch at the server boundary.

## Replication and interest

`SpatialHashGrid` indexes entity positions by fixed-size 3D cells and performs exact spherical distance filtering after bucket lookup. `ReplicationManager` maintains a known-entity revision set per client. The first build is a snapshot; later builds contain changed/new entities and despawn IDs for entities that leave the client's interest set. A state revision must increase whenever replicated state changes.

`estimated_bytes` is an accounting estimate, not serialized wire size. No compression, quantization, prioritization, bandwidth budget, or packet fragmentation is applied yet. Batches must be encoded explicitly before passing them to DWEP channels.

## Benchmark

Run `dwe_replication_loadgen` (optionally `--entities N`). It creates a synthetic entity world, places clients in a deterministic layout, and performs ten replication rounds for 128, 500 and 2000 clients. It reports generated entity updates, estimated payload bytes, generation rate and wall time. This isolates CPU and interest/revision work; it does not open sockets or measure network throughput. Use the existing `dwe_loadgen --mode udp` separately for transport tests.

## Follow-up

1. Add a bounded, versioned binary codec with explicit integer endianness and quantized position representation.
2. Integrate snapshot/delta messages with `Snapshot` and `WorldSync` channels, respecting the 1200-byte datagram ceiling.
3. Add per-client byte budgets, priority scheduling, congestion feedback and packet-level metrics.
4. Add distributed lease fencing and region migration protocol before multi-server ownership is enabled.
5. Benchmark real UDP sessions at 128/500/2000 connected clients and report server CPU, packet rate, bytes/s and p50/p95 latency.
