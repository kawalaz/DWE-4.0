# DWE Foundation 0.4.0 - Network Security

Standalone C++20 networking foundation for the Distributed World Engine.
Unreal Engine 5 remains the planned game client/presentation layer; this repository builds the server-side runtime independently.

## What 0.4.0 adds (on top of 0.3.0's reliability layer)

| # | Feature | Status |
|---|---|---|
| 1 | **Handshake cookies** - stateless protection against spoofed source addresses | done, tested |
| 2 | **Authentication interface** (`IAuthenticator`, async-capable) + signed single-use token reference implementation | done, tested |
| 3 | **Replay protection** - per-packet tag + packet number + 1024-wide replay window | done, tested - **see the limit below** |
| - | CI workflow for MSVC / GCC / Clang (`.github/workflows/ci.yml`) | written, **never run** |

### Read this before relying on it

0.4.0 stops an attacker who **cannot read** the victim's traffic: off-path spoofers (state exhaustion, reflection, injecting
or forging packets, forged handshake replies) and anyone who recorded traffic without seeing the handshake (replay).
It does **not** stop an attacker who can read the handshake, because the session key travels in the clear inside `Welcome`.
There is **no encryption** and **no server authentication**, and login credentials are visible to a sniffer. Closing that
gap needs an authenticated key exchange from a vetted library or from GameNetworkingSockets (ADR-0005). The SHA-256 / HMAC
code is verified against Python but is **unaudited**. Full model: `docs/architecture/security.md`.

## Requirements

- CMake 3.20+
- C++20 compiler: Visual Studio 2022 (MSVC) on Windows, GCC 11+ or Clang 14+ on Linux.
- No third-party packages (GameNetworkingSockets only for the optional, experimental `-DDWE_WITH_GNS=ON`).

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
SECRET=$(openssl rand -hex 32)                      # any hex string of at least 16 bytes
./build/dwe_server 27015 128 --auth-secret $SECRET
TOKEN=$(./build/dwe_token $SECRET 1001 300)         # player 1001, valid for 300 s, accepted once
./build/dwe_client 127.0.0.1 27015 "hello" --token $TOKEN
```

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

Per endpoint 200 packets/s (burst 400) and 256 KiB/s (burst 512 KiB); `Hello` 2/s (burst 6); logins 0.5/s (burst 5) per
endpoint; globally 1000 new sessions/s and 20 000 cookies/s; at most 65 536 tracked endpoints. Over-limit packets are dropped
silently. The limiter does not distinguish channels yet.

## Tests

`ctest` runs 17 tests: crypto, packet codecs, sequence tracking, replay window, CLI parsing, reliable channel, channel manager,
rate limiter, simulated network, UDP socket, authenticator, connection manager (cookies, login, tags, replays, limits, fuzz),
end-to-end reliability and **security** scenarios on the simulator, a real-UDP flow with 25% loss per direction, the transport
contract, and two load-generator smoke runs. Soak: `DWE_TEST_SEEDS=300 ./build/dwe_reliability_tests`.
Test quality was checked by injecting deliberate defects (mutation testing); see `docs/architecture/security.md`.

## GameNetworkingSockets (experimental)

`-DDWE_WITH_GNS=ON` compiles `GnsTransport`, written against the public API **without access to the library**; it has never
been compiled against it. Run `ctest -R dwe_transport_contract` after building with GNS installed (or the manual `gns` job in
the CI workflow) and expect to fix API details. GNS would also provide encryption and authentication that this project does
not. See `docs/decisions/ADR-0004-gns-adapter.md`.

## Important limitations

- **No encryption, no server authentication, key and credentials readable by an on-path attacker** (see above and `security.md`).
- Spoofing a victim's address can exhaust its per-endpoint packet budget (the limiter runs before the tag check); a flood above
  the global cookie limit slows new connections down, existing sessions are not affected.
- **No fragmentation** (messages above 1163 bytes are refused) and **no congestion control**.
- The connection survives roughly 25% loss per direction; a reliable channel is failed only when its peer is also silent for 5 s
  or a message is outstanding for 30 s.
- `config/server/development.json` documents the defaults but is not loaded; use the command-line flags. `--auth-secret` is
  visible in process listings.
- **Not verified on Windows/MSVC** (nothing was built or run there) and not on a real network. The CI workflow is untested.
- The server is a single-threaded receive loop; replication, region ownership and persistence are future milestones.
- The echo server is a test handler, not gameplay. Do not expose this development server to the public internet.

## Next milestone (0.5.0)

Fragmentation and reassembly, congestion control, priority-aware (post-authentication) rate limiting for Combat / Input /
Snapshot; then an authenticated key exchange or the GNS transport, and the first run of the CI workflow on MSVC.
