# DWE Foundation 0.9.0 - Inter-Server Handoff Transport

Current world replication milestone: **0.9.0 – Inter-Server Handoff Transport**. See [world replication architecture](docs/architecture/world-replication.md) for the bounded DWHT message envelope and its authentication boundary.

Standalone C++20 networking foundation for the Distributed World Engine.
Unreal Engine 5 remains the planned game client/presentation layer; this repository builds the server-side runtime independently.

## What 0.5.0 adds

The first standalone world-replication foundation is available as `dwe_world`:

- strongly typed `EntityID`, `WorldID`, `RegionID`, `SectorID`, `CellID` and generation-aware `EntityHandle`;
- entity registry, entity types and revisioned state;
- world cell coordinate mapping;
- single-owner region authority with explicit ownership transfer and lease epochs;
- per-client snapshots, revision-based deltas and despawn notifications;
- spatial-hash interest queries with exact radius filtering;
- `dwe_replication_loadgen` real loopback UDP benchmark: authenticates client sessions, sends DWRP Snapshot/Delta chunks over WorldSync, verifies client-side assembly/application, and reports payload throughput plus p50/p95/p99 batch latency.

The replication core, DWEP application bridge and first DWRP-over-UDP loopback benchmark are implemented. The benchmark uses real UDP sockets and the actual client receiver, but loopback results must not be interpreted as internet/WAN capacity. See `docs/architecture/world-replication.md`.


### Fair multi-client dispatch (0.5.9)

- `ReplicationOutbox::dispatch_all` schedules configured clients in stable round-robin order.
- Per-client packet budgets prevent one busy client from consuming the entire dispatch pass; a total packet budget caps work per tick.
- A transport rejection retains that client's packet and ends only its turn. The scheduler continues dispatching other clients.
- The round-robin cursor rotates between calls to avoid persistent preference for the lowest client ID.

### Coordinated region migration (0.6.1)

- Added `RegionMigrationCoordinator` to keep `RegionAuthority` leases and `WorldRegionDirectory` routes in sync.
- Initial region assignment now creates the authority lease and its routing record through one serialized coordinator API.
- Migration commit checks source owner, current epoch, target availability and the exact next epoch before transferring authority.
- The old owner remains authoritative while a route is staged as Migrating; after commit the old owner is fenced and the directory publishes the same new owner/epoch as the authority lease.
- A target that goes Offline before commit blocks the transfer without changing the authority lease. A previously reserved Draining target may finish its migration.
- Host code must serialize coordinator calls on one world/control-plane thread. This is not a distributed transaction or consensus protocol.

### Inter-server handoff transport boundary (0.9.0)

- DWHT provides bounded handoff message framing over the reliable-ordered `WorldSync` channel.
- `RegionHandoffPeerDirectory` binds sessions only from an `IAuthenticatedServerTransport` identity assertion for that exact session.
- The current DWEP/UDP server does not implement this interface. Missing identity evidence is rejected; do not enable inter-server handoff in production until a vetted mTLS/equivalent adapter is integrated.
- The selected design is a separate TCP + OpenSSL mTLS control plane; TLS is not forced through the datagram-oriented gameplay `ITransport`. See [control-plane architecture](docs/architecture/inter-server-control-plane.md) and [ADR-0007](docs/decisions/ADR-0007-mtls-control-plane.md).
- The optional `DWE_WITH_MTLS=ON` target now configures OpenSSL client/server contexts to require peer-chain verification and registers a peer only after a completed handshake, a valid chain, both `clientAuth` and `serverAuth` EKUs, and exactly one URI SAN mapped through an explicit allow-list to `ServerID`.
- The bounded incremental stream-frame codec is implemented and tested for fragmented/coalesced reads and oversized lengths. The TCP listener, socket I/O, deadlines, backpressure, certificate revocation and production cross-process handoff are **not implemented yet**. The mTLS adapter is not production-ready.
- The player login authenticator, packet session tag, source IP and a claimed `ServerID` are not server identity proofs.

### Coordinated region handoff (0.8.0)

- `RegionHandoffCoordinator` joins bounded snapshot transfer with region migration.
- The source remains authoritative while the target stages a validated snapshot and contiguous final catch-up deltas.
- Source mutations must be frozen before final-delta sealing; ownership changes only after the staged state is complete.
- Target activation is retryable after the ownership epoch is fenced. Rollback to the old owner is forbidden after that point.
- This remains serialized in-process orchestration. Authenticated cross-process transport, durable leases and crash recovery are not implemented.

### Multi-server region directory (0.6.0)

- Added `WorldRegionDirectory`: explicit `RegionID -> ServerID + ownership epoch` routing records.
- Server availability distinguishes Online, Draining and Offline; draining servers cannot receive new region assignments.
- Region migration routing is staged: the source remains authoritative while Migrating, and the directory changes owner only after the existing `RegionAuthority::transfer` succeeds and the exact next epoch is supplied.
- Stale owners, stale epochs, duplicate commits and invalid migration targets are rejected. Offline owners resolve as Unavailable rather than being silently reassigned.
- This is an in-process control-plane directory, not distributed consensus, health-check infrastructure or an automatic network router.

### Sustained replication workload and telemetry (0.5.7)

- The DWRP UDP load generator now runs a configurable sequence of Delta ticks after the initial Snapshot (--ticks, default 10).
- Each tick waits for every connected client to apply the preceding batch before sending the next one, exercising sustained multi-tick delivery rather than a single Snapshot/Delta pair.
- ReplicationLoadMetrics tracks per-client queued batches/bytes, sent and acknowledged batches, outstanding work, retries, ACK timeouts, last/max ACK latency and EWMA latency.
- Slow-client detection uses configurable queue depth/bytes, EWMA ACK latency and consecutive ACK-timeout thresholds.
- The benchmark reports the slow-client count and maximum per-client ACK-latency EWMA. It remains a loopback benchmark and does not yet model WAN congestion or measure process CPU.

Run with dwe_replication_loadgen --clients 128 --entities 256 --ticks 100 --timeout 30, or pass -Ticks 100 to the PowerShell script.

### Automatic application-level recovery (0.5.6)

- `ReplicationSessionCoordinator` binds authenticated DWEP sessions to server-owned `ClientID` values; clients cannot select another client's replication state.
- Deltas are gated until the preceding logical batch receives an application ACK.
- Resync requests automatically reset the replication baseline and send a fresh Snapshot; deltas remain blocked until that Snapshot is applied and acknowledged.
- Application ACK timeouts trigger the same replacement-Snapshot recovery path.
- UDP integration coverage exercises initial Snapshot, ACK-gated Delta, explicit Resync, automatic recovery and timeout recovery.

### Replication wire and transport layer (0.5.3)

- `ReplicationWire.h`: DWRP v2 binary Snapshot/Delta codec, 64-bit batch sequences, millimetre/centimetre transform quantization, varint encoding and DWEP-safe chunking.
- Bounded chunk assembly with out-of-order delivery, timeout/memory limits, idempotent duplicate handling and conflicting-duplicate rejection.
- `ReplicationManager::build` is non-committing; `commit` advances client revisions only after the complete batch has been accepted by the reliable channel queue.
- `ReplicationServerBridge.h` sends all DWRP chunks through authenticated DWEP `WorldSync` (reliable-ordered), then commits the batch. It intentionally avoids `Snapshot` for fragmented batches because that channel is newest-wins.
- Per-client weighted 8:4:2:1 priority scheduler (Critical/High/Normal/Low) with byte token-bucket budgeting, atomic all-chunk admission, and retry-safe transport dispatch.
- Region migration state machine with lease-epoch fencing (prepare/freeze/commit/activate).
- `queue_replication_batch` and `flush_replication_outbox` connect the bounded outbox to the reliable `WorldSync` channel; rejected sends remain queued and do not spend tokens.
- `dwe_replication_wire_tests` covers wire round trips, 64-bit sequences, chunk bounds/duplicates, retry-safe commits, weighted fairness, atomic queue admission and stale-owner rejection.
- `scripts/udp_replication_load_test.ps1` runs the DWRP-specific UDP loopback benchmark at 128/500/2000 clients.

## What 0.4.1 fixes

Two weaknesses of the 0.4.0 admission path (documented there as limitations, reproduced and measured before the fix):

| Weakness in 0.4.0 | Measured on 0.4.0 | Measured on 0.4.1 |
|---|---|---|
| **Limiter tables filled up before the cookie check.** Anyone forging source addresses could fill them, after which legitimate *new* clients were refused. | after 70 000 forged packets a legitimate new client was refused; at a 700 000 pps forged-Hello flood **24 of 100** clients connected | admitted; the same flood: **95 of 100** connected (the rest is bounded by the simulated server's own capacity) |
| **A victim's packet budget could be exhausted by forging its address** (the limiter ran before the tag check). | 20 000 forged pps naming the victim: **2 of 100** genuine packets accepted | **100 of 100** accepted |

How: nothing is keyed by a forgeable address in a table that can fill up. Unknown senders may only send `Hello`, limited in a
**fixed-size, salted hash table**; packets for an established session pass through a global **verification budget** (a CPU
guard) and are limited per **session** only after their tag verified, so forgeries cannot spend a victim's budget.
Key management was tightened: system CSPRNG with explicit failure (no weak keys, ever), cookie-secret **rotation**, key
material wiped from memory, secrets from **files** (permission-checked) or the environment, login-secret **rotation**,
refusal of weak secrets. Details: `docs/architecture/security.md`, ADR-0006, `CHANGELOG.md`.

## What 0.4.0 added (on top of 0.3.0's reliability layer)

| # | Feature | Status |
|---|---|---|
| 1 | **Handshake cookies** - stateless protection against spoofed source addresses | done, tested |
| 2 | **Authentication interface** (`IAuthenticator`, async-capable) + signed single-use token reference implementation | done, tested |
| 3 | **Replay protection** - per-packet tag + packet number + 1024-wide replay window | done, tested - **see the limit below** |
| - | CI workflow for MSVC / GCC / Clang (`.github/workflows/ci.yml`) | written, **never run** |

### Read this before relying on it

0.4.x stops an attacker who **cannot read** the victim's traffic: off-path spoofers (state exhaustion, reflection, injecting
or forging packets, forged handshake replies) and anyone who recorded traffic without seeing the handshake (replay).
It does **not** stop an attacker who can read the handshake, because the session key travels in the clear inside `Welcome`.
There is **no encryption** and **no server authentication**, and login credentials are visible to a sniffer. Closing that
gap needs an authenticated key exchange from a vetted library or from GameNetworkingSockets (ADR-0005). The SHA-256 / HMAC
code is verified against Python but is **unaudited**. Full model: `docs/architecture/security.md`.

## Requirements

- CMake 3.20+
- C++20 compiler: Visual Studio 2022 (MSVC) on Windows, GCC 11+ or Clang 14+ on Linux.
- No third-party packages for the default build. Optional integrations: GameNetworkingSockets (`-DDWE_WITH_GNS=ON`, experimental) and OpenSSL 1.1.1+ (`-DDWE_WITH_MTLS=ON`, inter-server mTLS identity adapter).

## Build on Windows 11 (PowerShell)

```powershell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --config Debug
ctest --test-dir build -C Debug --output-on-failure
```

```powershell
.\build\Debug\dwe_server.exe 27015 128
.\build\Debug\dwe_client.exe 127.0.0.1 27015 "hello DWE 0.4.0"
```

With a single-config generator (e.g. Ninja), executables are directly under `build/`.

## Build on Linux

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
./build/dwe_server 27015 128
./build/dwe_client 127.0.0.1 27015 "hello DWE 0.4.0"
```

## Logging in with tokens

By default every client is an anonymous guest (player 0). To require a login, start the server with a shared secret and
give clients tokens minted with the same secret (a real login service would do the minting):

```bash
umask 077 && openssl rand -hex 32 > login.key       # 32 random bytes as hex (>= 16 bytes required); keep it private
./build/dwe_server 27015 128 --auth-secret-file login.key
TOKEN=$(./build/dwe_token --secret-file login.key 1001 300)   # player 1001, valid for 300 s, accepted once
./build/dwe_client 127.0.0.1 27015 "hello" --token $TOKEN
```

Prefer `--auth-secret-file` (on POSIX the file must not be readable by group or others, like an ssh key) or the environment
variable `DWE_AUTH_SECRET`: a secret given as `--auth-secret HEX` is visible in the process list. **Rotating the secret:** start
signing with the new secret and keep the old one for the tokens still in circulation
(`--auth-secret-file new.key --auth-secret-previous-file old.key`), then drop the old one once its tokens have expired.

A refused login ends quickly with `authentication failed`. A token is single-use (`--token-reuse` relaxes that); a player who
logs in twice replaces the old session (`--duplicate-login reject` refuses the new one). In code, implement
`dwe::network::IAuthenticator` (it may answer asynchronously) and put it in `ConnectionConfig::security.authenticator`.
Remember that the credentials are visible on the wire (see above).

## Programs

```
dwe_server [port] [max-sessions] [--transport udp|gns] [--verbose] [--no-echo]
           [--rate-pps N] [--rate-kbps N] [--no-rate-limit] [--drop P] [--stats-interval SEC]
           [--auth-secret HEX] [--token-reuse] [--duplicate-login kick|reject]
dwe_client <host> <port> [message] [--transport udp|gns] [--drop P] [--timeout SEC] [--token HEX]
dwe_token  <secret-hex> <player-id> [ttl-seconds]
dwe_loadgen [--mode sim|udp] [--clients N] [--duration SEC] [--ramp-rate N/s] [--drain SEC] [--seed S]
            [--reliable-hz H] [--input-hz H] [--snapshot-hz H] [--payload B] [--auth]
            sim: [--loss P] [--dup P] [--reorder P] [--latency MS] [--jitter MS] [--spoof-flood N] [--no-server-rate-limit]
            udp: [--host H] [--port P] [--threads N] [--drop P] [--transport udp|gns] [--auth-secret HEX]
```

### DWRP replication load test

The dedicated benchmark starts a loopback UDP server and real client sockets, then sends and applies DWRP Snapshot and Delta batches:

```powershell
.\build\Release\dwe_replication_loadgen.exe --clients 128 --entities 256 --timeout 30
.\scripts\udp_replication_load_test.ps1 -ClientCounts @(128,500,2000,5000)
```

On Linux, use `./build/dwe_replication_loadgen --clients 128 --entities 256 --timeout 30`.
The reported throughput is loopback payload throughput, not WAN capacity.

### Load testing

```bash
# deterministic, in one process: 1000 clients logged in with tokens, 5% loss, while an attacker forges 50 000 Hello/s
./build/dwe_loadgen --mode sim --clients 1000 --duration 20 --auth --spoof-flood 50000 \
    --loss 0.05 --latency 40 --jitter 10 --dup 0.02 --reorder 0.1
# real sockets against a running server
./build/dwe_server 27015 3000 --auth-secret $SECRET &
./build/dwe_loadgen --mode udp --port 27015 --clients 2000 --duration 15 --threads 2 --auth-secret $SECRET
```
Every client checks that reliable echoes return exactly once and in order; the verdict (and the exit code) also fails if a
spoofed Hello created a session.

## Measured (1-core sandbox, server and generator sharing the core)

| scenario | result |
|---|---|
| 1000 clients, 5% loss, 2% dup, 10% reorder (simulated) | 205 050 reliable messages, all exactly once; server about 17% of one core (about 9% before packet authentication) |
| same + a spoofed flood of 1.24 million forged Hellos | no session created by the attacker; all clients connect, 202 155 messages exactly once; server 35-42% of a core (two runs); handshake p95 rose from about 0.2 s to 2 s (the global cookie limit is shared, see limitations) |
| spoofed Hellos naming a bystander (10 000 forged packets, 760 000 bytes) | the bystander receives 540 bytes |
| 1200 forged packets in each direction into a live session | all rejected by the tag; nothing reaches the game code |
| replaying a recorded session (327 packets to the server, 329 to the client) | all dropped; exactly-once preserved |
| hostile network (25% loss per direction, 20% dup, heavy reordering), 400 seeds | exactly once and in order every time |

## Protocol (DWEP v3)

Envelope as before (magic `DWE1`, version **3**, type, sequence, length, payload up to 1188 bytes, datagram at most 1200).
New: `Challenge` and `Reject` messages; `Hello` with nonce, cookie and credentials, padded to 64 bytes; `Welcome` with the
session key and player ID; a 16-byte trailer (packet number + tag) on session packets. A message may carry at most **1163**
bytes. Channels and their delivery modes are unchanged (Control, Combat, Inventory, Destruction, WorldSync reliable-ordered;
Input unreliable with a duplicate window; Snapshot newest-wins). Specification: `docs/protocols/dwep-v3.md`;
reliability design: `docs/architecture/reliability.md`.

## Rate limiting (defaults)

Admission has two tiers (details in `security.md`). **Before authentication:** datagrams from unknown endpoints are accepted
only if they are a `Hello` (all others are dropped without any state); `Hello` is limited to 4/s (burst 8) per endpoint in a
fixed-size salted table of 65 536 slots, and globally to 100 000 cookies/s and 1000 new sessions/s; packets for an established
session draw on a global verification budget of 500 000 tag checks/s. **After authentication:** per session 200 packets/s (burst
400) and 256 KiB/s (burst 512 KiB); login attempts 0.5/s (burst 5) per cookie-verified endpoint. Over-limit packets are dropped
silently. The limiter does not distinguish channels yet.

## Tests

`ctest` currently runs 27 tests: crypto, packet codecs, sequence tracking, replay window, CLI parsing, reliable channel, channel manager,
rate limiter, simulated network, UDP socket, authenticator, connection manager (cookies, login, tags, replays, limits, fuzz),
end-to-end reliability, **security** and **resilience** scenarios on the simulator, a real-UDP flow with 25% loss per direction, the transport
contract, and two load-generator smoke runs. Soak: `DWE_TEST_SEEDS=300 ./build/dwe_reliability_tests`.
Test quality was checked by injecting deliberate defects (mutation testing); see `docs/architecture/security.md`.

## GameNetworkingSockets (experimental)

`-DDWE_WITH_GNS=ON` compiles `GnsTransport`, written against the public API **without access to the library**; it has never
been compiled against it. Run `ctest -R dwe_transport_contract` after building with GNS installed (or the manual `gns` job in
the CI workflow) and expect to fix API details. GNS would also provide encryption and authentication that this project does
not. See `docs/decisions/ADR-0004-gns-adapter.md`.

## Important limitations

- **The DWEP gameplay data plane has no encryption or server authentication;** its session key and login credentials are readable by an on-path attacker. The separate inter-server mTLS control plane is not implemented yet (see `security.md` and [ADR-0007](docs/decisions/ADR-0007-mtls-control-plane.md)).
- A flood beyond what the server can process (and beyond the global cookie budget) still delays *new* connections: unlimited
  forged Hellos cannot be told apart from real ones. Forged packets above the global verification budget (500 000/s) are shed
  unverified and then also hit genuine session packets, in proportion. Both degrade gracefully and no longer depend on the
  attacker forging a specific address.
- **No fragmentation** (messages above 1163 bytes are refused) and **no congestion control**.
- The connection survives roughly 25% loss per direction; a reliable channel is failed only when its peer is also silent for 5 s
  or a message is outstanding for 30 s.
- `config/server/development.json` documents the defaults but is not loaded; use the command-line flags. A secret given with
  `--auth-secret HEX` is visible in process listings (use a file or `DWE_AUTH_SECRET`). On Windows the permissions of a secret
  file are not checked. The Windows random-source branch (`BCryptGenRandom`) was only type-checked, never built or run.
- **Not verified on Windows/MSVC** (nothing was built or run there) and not on a real network. The CI workflow is untested.
- The server is a single-threaded receive loop; replication, region ownership and persistence are future milestones.
- The echo server is a test handler, not gameplay. Do not expose this development server to the public internet.

## Per-client backpressure telemetry (0.5.8)

`ReplicationOutbox::configure` accepts an optional `ReplicationLoadMetrics*`. With it attached, queue admission, accepted transport dispatch and rejected-send retries update that client's backlog and retry counters. A failed send keeps the packet queued and does not consume byte tokens. The outbox keeps client queues and rate budgets independent; the host schedules each client's dispatch separately. Enable `set_slow_client_backpressure` to defer new Normal/Low batches for a slow client while preserving Critical/High admission. The caller must retry deferred batches. This is not WAN congestion control.

## Next

Next: implement the TCP accept/connect runtime around the OpenSSL mTLS contexts and bounded stream codec, then add real two-process certificate/handshake tests, deadlines and backpressure. Certificate revocation/rotation policy and durable ownership fencing remain open; the current region directory is still only an in-process routing primitive. The DWEP gameplay data plane still needs its own vetted encryption/authenticated key exchange.

### Optional OpenSSL mTLS adapter

The default build remains dependency-free. On Linux with OpenSSL 1.1.1+ installed:

```bash
cmake -S . -B build-mtls -DCMAKE_BUILD_TYPE=Release -DDWE_WITH_MTLS=ON
cmake --build build-mtls -j
ctest --test-dir build-mtls -R dwe_mtls_tests --output-on-failure
```

This currently builds the TLS context configuration and verified-peer identity registry. It is not yet a TCP listener or a complete inter-server connection runtime.