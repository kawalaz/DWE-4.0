## Unreleased

- Added optional `DWE_WITH_MTLS` OpenSSL client/server TLS context configuration and a fail-closed authenticated peer registry. Peer binding requires a completed TLS handshake, verified certificate chain, both clientAuth/serverAuth EKUs and exactly one URI SAN mapped through an explicit allow-list to `ServerID`.
- Added a bounded, versioned control-plane stream-frame codec with incremental decoding for fragmented/coalesced TCP reads, pre-allocation payload caps and per-feed frame limits.
- Added a dedicated optional CI build/test job for the mTLS adapter. TCP accept/connect, socket I/O, deadlines, connection-wide backpressure, certificate revocation and production cross-process handoff remain unimplemented.

## Unreleased

- Documented the separate TCP + OpenSSL mTLS control-plane architecture for server-to-server identity and handoff traffic; the datagram-oriented DWEP gameplay transport remains unchanged.
- Added ADR-0007 and implementation requirements for certificate-chain validation, URI-SAN-to-ServerID mapping, bounded stream framing, backpressure and cross-process security tests.
- No TLS implementation, certificate validation or production server authentication is included in this documentation-only step.

## 0.9.0 - Inter-Server Handoff Wire Transport

- Added a bounded, versioned DWHT frame codec for handoff manifests, snapshot chunks, final deltas, ACK/NACK, abort and status messages.
- Bound each frame to explicit source/target server IDs, region, source ownership epoch, transfer ID and monotonic message sequence; malformed, truncated, oversized and unsupported frames are rejected.
- Added a fail-closed authenticated-transport identity contract. The peer directory can bind a session only when a trusted transport adapter supplies a verified server identity; the plain DWEP/UDP server does not implement this contract.
- Added tests for round-trip encoding, invalid headers and payloads, size limits, peer identity spoofing, duplicate bindings and session removal.
- Security boundary: no mutual-authentication transport implementation is included yet. `IAuthenticatedServerTransport` is an integration contract for a future mTLS or equivalent vetted transport; the current DWEP/UDP server fails closed and cannot bind handoff peers. The existing player-login flow is not server authentication. No encryption, durable delivery, consensus or crash recovery is claimed.

## 0.8.0 - Coordinated Region Handoff

- Added a host-driven handoff state machine joining region snapshot staging with the existing migration coordinator.
- Enforces snapshot identity and source epoch, source freeze before final catch-up, contiguous final-delta sequences, and an explicit final-delta seal.
- Fences authority only after snapshot and final deltas are staged; target activation is retryable after the authority commit and old-owner rollback is prohibited after fencing.
- Pre-commit abort returns routing to the source and supports retrying source unfreeze.
- Added lifecycle tests for stale snapshots, freeze failure, delta gaps, failed delta application, commit, retryable activation and abort.
- This remains a serialized in-process orchestration primitive. Host callbacks must stage data off-line and atomically publish the target state; durable recovery, authenticated cross-process transport and distributed consensus are not implemented.

## 0.7.0 - Region State Handoff

- Added deterministic region entity snapshot export from `EntityRegistry`.
- Added versioned region-state binary encoding with identity, ownership epoch, sequence, entity state and bounded payload validation.
- Added bounded chunk packaging and target-side staging with out-of-order delivery, duplicate/conflict handling, timeout, checksum validation and retryable atomic activation callback.
- Added tests for round-trip handoff, incomplete activation rejection, stale epoch/sequence, chunk conflicts, limits, non-finite transforms and activation retry.
- The transfer primitive does not yet provide cross-process transport, source freeze/final catch-up, durable recovery or distributed authority commit.

## 0.6.1 - Coordinated Region Migration

- Added `RegionMigrationCoordinator` to synchronize `RegionAuthority` leases with `WorldRegionDirectory` routes.
- Added epoch-aware authority transfer preflight and overflow protection.
- Added directory preflight checks for initial assignment and migration commit.
- Added tests for synchronized assignment, stale-owner fencing, failed migration when a target goes offline, retry after recovery, abort, and completion by a reserved draining target.
- Documented the serialized single-threaded contract and the remaining distributed-system requirements.

## 0.6.0 - World Region Directory

- Added `WorldRegionDirectory` mapping regions to server owners and monotonic lease epochs.
- Added explicit server availability states (Online, Draining, Offline) and rejection of new assignments to draining/offline servers.
- Added staged migration routing with old-owner retention, exact-next-epoch commit, stale-owner fencing and abort handling.
- Added unit tests for owner lookup, duplicate assignment, migration state, epoch validation, server availability and unassigned regions.
- This is an in-process control-plane primitive; distributed consensus, durable handoff and network routing remain future work.

## 0.5.9 - Fair Multi-client Dispatch

- Added a stable round-robin `ReplicationOutbox::dispatch_all` scheduler with per-client and total packet budgets.
- A transport rejection stops only the affected client's turn; other clients continue to receive dispatch opportunities.
- Added regression coverage for slow-client isolation, retained failed packets and round-robin service order.

## 0.5.8 - Per-client Backpressure and Outbox Telemetry

- Connected `ReplicationOutbox` enqueue, successful dispatch, and rejected-send retry events to optional per-client `ReplicationLoadMetrics` telemetry.
- Preserved independent per-client queues, token buckets, byte caps and scheduling cursors; a failed dispatch leaves only that client's packet queued.
- Added regression coverage for queue byte/count accounting, retry retention, dequeue accounting and client cleanup.

## 0.5.7 - Sustained Replication Load

- Extended the real UDP DWRP load generator with configurable multi-tick Delta workloads.
- Added per-client replication backlog, outstanding batch, retry, ACK timeout and ACK-latency EWMA telemetry.
- Added configurable slow-client detection thresholds and unit coverage for telemetry accounting.

## 0.5.6 - Automatic Replication Recovery

- Added `ReplicationSessionCoordinator` to bind authenticated sessions to server-owned client identities.
- Added ACK-gated delta delivery, automatic replacement snapshots after Resync requests, and application ACK timeout recovery.
- Added `ReplicationManager::force_snapshot` to reset a client's baseline without reusing sequence numbers.
- Extended real UDP integration coverage for explicit resync and ACK timeout recovery.

## 0.5.5 - Application ACK and Resynchronization

- Added fixed-width DWRP application acknowledgement and resync control messages.
- Added per-client ACK tracking with future/backwards acknowledgement rejection and snapshot-required state.
- Added unit coverage for control-wire validation, 64-bit sequences, acknowledgement progression and resync recovery.

# Changelog

## 0.5.4 - DWRP UDP Replication Benchmark

### Added
- Dedicated `dwe_replication_loadgen` workload using real loopback UDP sockets, DWEP handshakes, DWRP Snapshot/Delta encoding, reliable `WorldSync` delivery and the client-side chunk assembler/receiver.
- Benchmark output for serialized DWRP payload bytes/chunks, payload throughput, p50/p95/p99 batch-delivery latency, applied-client count and server transport counters.
- PowerShell runner for repeatable 128/500/2000-client runs, with optional 5000-client configuration.

### Notes
- Results measure loopback behavior and must not be interpreted as WAN or internet capacity.
- CI for this change is queued; no successful build/test result is claimed yet.


## 0.4.1 - Security Hotfix

Fixes two weaknesses of the 0.4.0 admission path (both documented there as limitations, reproduced and measured first) and
tightens key management. See `docs/decisions/ADR-0006-admission-control-and-key-management.md`.

### Fixed (security)
- **Limiter tables could be saturated before the handshake cookie was checked.** The per-endpoint tables were keyed by the
  forgeable source address; 70 000 forged packets filled them and a legitimate new client was refused (a 700 000 pps forged-Hello
  flood left 24 of 100 clients connected). Admission no longer keeps any state keyed by an unverified address: unknown endpoints
  may only send `Hello`, limited in a **fixed-size salted hash table** that cannot fill up (95 of 100 connect under the same flood).
- **A victim's packet budget could be exhausted by forging its address** (20 000 forged pps: 2 of 100 genuine packets accepted).
  Session packets now pass a global verification budget (CPU guard) and are limited **per session after the tag verified**, so a
  forgery cannot spend anybody's budget (100 of 100 accepted).
- A partial wipe of key schedules (`total_bytes_` was left in memory because a plain assignment before the end of an object's
  lifetime may be optimized away); found by the new zeroization test.

### Added
- **Key management**: OS CSPRNG called directly (`getrandom` / `BCryptGenRandom` / `arc4random_buf`) with explicit failure
  (`RandomFn` returns `bool`; the server refuses to start without randomness, a login that cannot get a session key is rejected
  without disturbing other sessions, a failed secret rotation keeps the old secret, a client does not connect without a nonce);
  **cookie-secret rotation** (default 10 min, one generation of overlap); wiping of HMAC key schedules, session keys, token
  secrets and the client's login token; login secrets from **files** (mode-checked on POSIX), `DWE_AUTH_SECRET` or the command
  line; login-secret **rotation** (`accept_also`, `--auth-secret-previous[-file]`, at most 4); refusal of secrets shorter than
  16 bytes; `ClientConnection::set_credentials`, `ClientConfig::random`.
- `HashedRateLimiter`, `ConnectionManager::admit_datagram` / `Admission`, new statistics (`dropped_malformed`,
  `dropped_unsolicited`, `hello_endpoint_limited`, `verification_shed`, `session_rate_limited`, `rng_failures`,
  `cookie_secret_rotations`), `Server` counter `dropped_unsolicited`, `dwe_token --secret-file`.
- Tests: `dwe_admission_tests` (saturation, victim exhaustion, 1 M forged Hello/s, CPU bound, state bounds, fuzz), `dwe_keys_tests`
  (rotation, failure injection, zeroization, secret rotation, files, environment, OS random), `dwe_resilience_tests` (end-to-end:
  200 000 forged packets naming a victim, 2.1 M forged Hellos while 30 clients connect, the CPU guard, rotation under live traffic,
  credential wiping). 21 deliberate defects injected; all detected.

### Changed (breaking for code that configures or embeds the server)
- `RateLimitConfig::packets/bytes` -> `session_packets/session_bytes` (per session, after authentication); new `verify_global`,
  `hello_slots`; `ConnectionManager::admit(endpoint, size, now)` -> `admit_datagram(endpoint, bytes, now)`.
- `RandomFn` now returns `bool`; `os_random` is `[[nodiscard]]`.
- `TokenAuthenticator` throws `std::invalid_argument` for a secret shorter than 16 bytes.
- Defaults: Hello per endpoint 4/s (burst 8) in a hashed table (was 2/s per endpoint in a map); cookie budget 100 000/s (was 20 000/s).
- `dwe_server --rate-pps/--rate-kbps` apply per session. `--auth-secret` is still accepted but discouraged (visible in `ps`).

### Known limitations
Unchanged from 0.4.0: the session key is sent in the clear (protection against attackers who cannot read the traffic), no encryption,
no server authentication. A flood beyond the server's capacity still delays new connections in proportion; forged session packets
above the global verification budget are shed unverified and then also hit genuine ones in proportion. The Windows branch of the
random source was only type-checked against a stub, and nothing was built or run on Windows/MSVC or with the real GNS library.

## 0.4.0 - Network Security

**Breaking:** the wire protocol is now DWEP **v3** (v1/v2 peers are rejected). The handshake needs two round trips,
`Hello` carries a nonce / cookie / credentials and is padded to 64 bytes, session packets carry a 16-byte authentication
trailer (so a message may carry at most 1163 bytes instead of 1179), the server no longer sends `Error` and does not answer
unauthenticated session packets, `ConnectionManager` has a new configuration (`security`) and result type.

### Added
- **Handshake cookies** (`Challenge` message): stateless address validation. A spoofed-source `Hello` flood creates no
  state and reflects nothing larger than the request. A cookie is valid for 10-20 s and does not survive a server restart.
- **Nonce echo** in Challenge / Welcome / Reject: forged handshake replies from an off-path attacker are ignored.
- **Authentication interface** `IAuthenticator` (synchronous or asynchronous with timeout and bounded pending logins),
  `AnonymousAuthenticator` (default) and `TokenAuthenticator` (HMAC-signed, expiring, single-use tokens); `Reject` message
  with reasons; player identity bound to the session (`player_id`); duplicate-login policy (`KickExisting` / `RejectNew`,
  `DisconnectReason::Replaced`); per-endpoint login-attempt limit; global cookie-computation limit.
- **Per-packet authentication**: 8-byte packet number and 8-byte HMAC tag on every session packet, per-direction keys,
  1024-wide **replay window**. Forged and replayed packets are dropped silently and do not refresh liveness.
- `dwe/core/Crypto` (SHA-256, HMAC-SHA-256, constant-time compare, random sources - **unaudited**, verified against Python
  on 18 056 random inputs), `ReplayWindow`, hex parsing.
- `dwe_token` (mints login tokens), `dwe_server --auth-secret / --token-reuse / --duplicate-login`, `dwe_client --token`,
  `dwe_loadgen --auth / --auth-secret / --spoof-flood`.
- `SimulatedNetwork::inject` (datagrams with a forged source address) and a shared test harness (`tests/common/SimWorld.h`).
- Tests: crypto, authenticator, replay window, v3 codecs, rewritten connection-manager suite, 8 end-to-end security scenarios
  (attacker that forges addresses and records traffic), seed-120 regression, authenticated load-generator smoke test with a
  spoofed flood. GitHub Actions workflow for MSVC / GCC / Clang (untested, see README).
- Docs: `security.md` (threat model), `dwep-v3.md`, ADR-0005.

### Changed
- A session is refreshed only by authenticated, fresh packets.
- Reliable-channel failure now also requires a silent peer (no verified packet for 5 s) and is bounded by a hard 30 s limit
  per message (see Fixed).
- Statistics: `ManagerStats` gained security counters (challenges, cookie failures, auth results, tag failures, replays).

### Fixed
- **A healthy client could be dropped at the tail of a stream** (found by a 150-seed soak with authenticated packets): the
  last message of a burst has no later acknowledgement to reset the retransmission budget, so at 25% loss per direction about
  1 stream tail in 9000 exhausted it although the peer was alive. A peer that keeps sending verified packets is no longer
  failed for lost acknowledgements (up to the 30 s bound).
- Network-level duplicates are now stopped by the replay window before they reach the channels.

### Known limitations
The session key is sent in the clear: protection holds against attackers who cannot read the traffic (off-path spoofers, late
taps), not against on-path attackers; there is no encryption and no server authentication; credentials are visible to a
sniffer. Spoofing a victim's address can exhaust its per-endpoint packet budget. A flood above the global cookie limit slows
new connections down. See `docs/architecture/security.md`. Still open from 0.3.0: no fragmentation, no congestion control,
GNS adapter unverified, nothing verified on Windows/MSVC.

## 0.3.0 - Network Reliability

**Breaking:** the wire protocol is now DWEP **v2**. v1 and v2 peers reject each other's packets
(`unsupported protocol version`); there is no negotiation. `ConnectionManager` no longer echoes
application data itself (see "Changed").

### Added
- **ACK + retransmission.** `Ack` message (selective: cumulative `next_expected` + 64-bit bitmap),
  RTT estimation (RFC 6298), exponential backoff, fast retransmit, bounded send window (64) and
  bounded backlog with back-pressure (`SendStatus::QueueFull`).
- **Reliable and unreliable channels with different delivery mechanisms** (fixed by the protocol):
  `ReliableOrdered` (Control, Combat, Inventory, Destruction, WorldSync), `Unreliable` with a
  duplicate / too-old window (Input), `UnreliableSequenced` - newest wins (Snapshot).
- **Sequence tracking.** Per-channel 32-bit sequence numbers with wrap-safe comparison
  (`dwe/core/Sequence.h`), duplicate and stale-packet detection on every channel.
- **Rate limiting.** Token buckets per endpoint (packets/s and bytes/s), a much tighter Hello limit
  per endpoint, a global session-creation limit, bounded limiter tables (spoofed-source floods cannot
  exhaust memory). Rate-limited datagrams get no reply.
- **Load generator** `dwe_loadgen`: `--mode sim` (deterministic, virtual time, in-process server,
  loss/duplication/reordering/latency model) and `--mode udp` (real sockets, multi-threaded, optional
  simulated loss). It verifies exactly-once / in-order delivery and exits non-zero on any violation.
- **Network impairment simulator** `SimulatedNetwork` (seeded, reproducible) and `LossyTransport`.
- **GameNetworkingSockets adapter** `GnsTransport` - **experimental, not compiled or run against the
  real library** (`-DDWE_WITH_GNS=ON`, off by default) - plus a transport contract test to verify it.
- `Server` and `ClientConnection` classes (the runtime moved out of `main()`): handshake with
  retransmission, keep-alive (Ping/Echo with RTT), graceful Disconnect with confirmation, server-initiated
  Disconnect on shutdown/timeout. Both take an injected transport and clock.
- `DisconnectAck` message; Disconnect payload now carries a reason.
- Socket buffer tuning (`ITransport::tune_buffers`); the server asks for 4 MiB receive / 1 MiB send.
- Server/client/loadgen options: `--transport`, `--drop`, rate-limit flags, `--stats-interval`.
- New tests: sequence, reliable channel (incl. randomized loss/dup/reorder, wrap-around), channel
  manager, rate limiter, simulated network, connection manager (ported + extended), end-to-end
  reliability over the simulator, real-UDP flow with loss, transport contract, load-generator smoke.

### Changed
- `Hello` must carry an 8-byte client nonce. A repeated Hello with the same nonce is a retransmission
  (answered idempotently); a different nonce from the same endpoint is a restarted client and replaces
  the old session, so stale sequence state is never inherited.
- `Ping`/`Echo` are now a session-scoped keep-alive and RTT probe.
- `ConnectionManager::process` returns delivered application messages (`result.delivered`) instead of
  echoing them; the echo is now a handler of `Server`.
- Per-endpoint limiter and `admit()` run before packet parsing.

### Fixed (relative to 0.2.0)
- `process()` swept the whole session table for expired sessions on **every packet** (O(sessions) per
  packet). Expiry is now exact per access plus a periodic sweep.
- Any unsupported message type, including `Error`, was answered with an `Error`: two servers could bounce
  packets forever. Reply-class messages (`Echo`, `Error`, `Welcome`, `Ack`, `DisconnectAck`) are never answered.
- The client accepted datagrams from any source. It now pins the server's address after the Welcome.
- Server and client statistics lost the counters of sessions that had already ended.
- Real-UDP load exposed kernel receive-queue overflow (`RcvbufErrors`) with 500 clients; fixed by buffer tuning.
- Keep-alive tuning: probing every 3 s with a 10 s silence limit left only 3 probes per window and disconnected
  healthy clients on lossy links (4.7% of 10 s windows at 20% loss per direction, found by the load test);
  now every 0.5 s = 20 probes (6.6e-8 at 25% loss per direction).
- The retransmission budget was counted per message; a lossy but alive link would eventually exhaust it.
  It now counts retransmissions without acknowledgement progress (as TCP does).

### Known limitations
See README "Important limitations". Notably: no fragmentation (messages must fit one datagram), no
congestion control, no authentication/encryption/handshake cookies, GNS adapter unverified.

## 0.2.0

- Added `ITransport` abstraction and `UdpTransport` adapter.
- Added DWEP message types Hello, Welcome, Disconnect, and ChannelData.
- Added session ID and logical channel payload codecs.
- Added `ConnectionManager` with endpoint-bound sessions, capacity limit, and idle expiry.
- Updated client/server to exercise session handshake and channel round trip.
- Added connection manager and UDP integration tests.
- Enforced 1200-byte maximum on outgoing UDP datagrams.

## 0.1.0

- Initial C++20/CMake foundation.
- DWEP v1 packet envelope, UDP socket, ping/echo sample, and basic tests.
