# DWE security model (0.4.0)

This document says what the security features of 0.4.0 protect against, what they do **not**, and how that was
checked. Read the "Not protected" column before relying on any of it.

## Attacker models

| Attacker | Capability |
|---|---|
| **Off-path spoofer** | Can send packets with any source address; cannot read packets sent to other addresses. |
| **Late tap** | Records traffic from some point on, but did not see a session's handshake. |
| **On-path passive** | Reads all traffic, including handshakes; does not modify. |
| **On-path active (MITM)** | Reads, drops, modifies and injects. |

## What is protected

| Threat | Off-path spoofer | Late tap | On-path passive | MITM |
|---|:---:|:---:|:---:|:---:|
| State exhaustion by spoofed `Hello` floods | **yes** (cookie) | yes | no | no |
| Reflection / amplification through the server | **yes** | yes | no | no |
| Injecting data, acks, Disconnect or Ping into a live session | **yes** (tag) | **yes** | **no** (it saw the key) | no |
| Forging the server's handshake replies to a connecting client | **yes** (nonce echo) | yes | no | no |
| Replaying recorded packets into a session (either direction) | yes | **yes** (packet number window) | **no** | no |
| Replaying recorded packets into a *later* session of the same endpoint | yes | **yes** (new keys) | yes | no |
| Keeping a dead peer "alive" with forged or replayed packets | **yes** | yes | no | no |
| Reading the traffic (confidentiality) | n/a - **nothing is encrypted** | | | |
| Knowing that the server is the genuine one | **no** (no server authentication) | | | |

The honest summary: 0.4.0 stops an attacker who **cannot see** the victim's traffic. It does not stop one who can,
because the session key is sent in the clear inside `Welcome`. Real protection against on-path attackers needs an
authenticated key exchange plus encryption; that is the job of a vetted library or of GameNetworkingSockets (see
ADR-0005). The interface is ready for it; the implementation is not in this project.

## Mechanisms

* **Handshake cookie.** The first `Hello` gets only a `Challenge` (36 bytes) carrying
  `cookie = HMAC-SHA-256(server secret, "DWE cookie v3" | epoch | client nonce | "ip:port")[0..16]`. The server stores
  nothing. A client that really receives packets at its claimed address echoes the cookie in a second `Hello`; only then
  is state allocated. A cookie is valid for the 10 s interval it was issued in and the next one; a server restart (new
  secret) invalidates all cookies. Hello is padded to 64 payload bytes so that a Challenge (24) or Welcome (56) is never
  larger than the request.
* **Nonce echo.** Every handshake reply echoes the client's random 64-bit nonce, which an off-path attacker cannot know:
  forged Challenge / Welcome / Reject are ignored.
* **Per-packet tag and packet number.** Every session-phase packet ends with an 8-byte packet number and an 8-byte tag
  `HMAC-SHA-256(direction key, version | type | sequence | packet number | payload)[0..8]`. Two keys (client->server,
  server->client) are derived from the 256-bit session key, so a packet cannot be reflected. Verification is
  constant-time; unauthenticated packets are dropped **silently** (no reply, so nothing to amplify or probe).
* **Replay window.** 1024 packet numbers wide; checked only after the tag verified. A replayed packet never refreshes the
  session's liveness and never counts as proof of life for the retransmission logic.
* **Authentication interface.** `IAuthenticator` (synchronous or asynchronous, with timeout and bounded pending logins)
  is called after the cookie check with the credentials from the second `Hello`. Credentials are never sent in the first
  `Hello`. Reference implementations: `AnonymousAuthenticator` (default) and `TokenAuthenticator` (HMAC-signed, expiring,
  single-use tokens). One session per player: `KickExisting` (default, the old session is told `Replaced`) or `RejectNew`.
* **Limits.** Cookies computed per second (global, 20 000), login attempts per endpoint (0.5/s, burst 5), Hello per endpoint
  and new sessions per second (as in 0.3.0).

## Primitives and their status

SHA-256 and HMAC are implemented in `dwe_core/Crypto` and were checked against Python's `hashlib`/`hmac` on 18 056 random
inputs (all block-boundary lengths, keys from 0 to 200 bytes) plus FIPS 180-4 and RFC 4231 vectors. **They are not
audited and not hardened against side channels beyond avoiding secret-dependent branches and table lookups.** Randomness
comes from `std::random_device` (operating-system entropy on MSVC, libstdc++ and libc++). For production, put a vetted
library (libsodium, OpenSSL, the platform API) behind the same interface. Tag lengths: 64 bits per packet (forgery
probability 2^-64 per attempt), 128 bits for cookies and tokens.

## Known limitations

* **Credentials travel in the clear.** A sniffer can read a login token. Tokens are short-lived and single-use, which only
  helps if the legitimate client uses its token first. Use an encrypted transport for real credentials.
* **The session key is sent in the clear** (see above). The same sniffer can then forge and replay.
* **No server authentication**: a client cannot tell the real server from an on-path impostor.
* **Spoofing a victim's address can exhaust the victim's per-endpoint packet budget** (the limiter runs before the tag
  check), causing it to lose packets. Priority-aware, per-session limiting after authentication is planned for 0.5.0.
* **A flood above the global cookie limit slows new connections down** (existing sessions are not affected): a spoofed
  flood of 50 000 Hello/s against 1000 simultaneously connecting clients raised the handshake p95 from about 0.2 s to 2 s
  and the worst case to 15 s, with no session created by the attacker.
* A replayed *Hello* inside the cookie lifetime (10-20 s) can re-create an empty session for the genuine endpoint. It has
  no keys the attacker knows, carries no traffic and idles out after 15 s.
* A Disconnect retransmitted after the session was removed cannot be confirmed (the keys are gone); the client gives up
  after 2 s and closes anyway.
* Command-line secrets (`--auth-secret`) are visible in process listings.

## How it was verified

* Unit tests for the primitives, the packet/handshake codecs (including flipping every bit of every sealed packet and
  token), the replay window (against a reference model), `ConnectionManager` (cookies, authentication, tags, replays,
  limits, 200 000 fuzzed packets) and `TokenAuthenticator`.
* End-to-end tests on the simulator with an attacker that forges source addresses and records traffic
  (`dwe_security_tests`): 1200 forged packets in each direction rejected by tag; forged handshake replies ignored;
  10 000 spoofed Hellos create no session and reflect 540 bytes for 760 000 bytes sent; every replayed packet dropped
  (327 of 327 towards the server, 329 of 329 towards the client); credentials absent from the first Hello; login, rejection, expiry, token reuse, duplicate login,
  server restart.
* **Mutation testing**: more than 50 deliberate defects in the security code (cookie not bound to the address, tag not
  checked, replay window off, liveness refreshed by unauthenticated packets, token signature truncated, ...) were injected;
  every non-equivalent one is detected. Four gaps this exposed in the tests (a Hello retransmission refreshing liveness,
  a token tag compared only partially, a fail-open used-token table, no replay attack on the client side) were closed.
* A million-packet spoofed Hello flood in `dwe_loadgen` created no session while 1000 clients connected and exchanged
  202 155 reliable messages exactly once; ASan/UBSan on the whole suite; 400-seed hostile-network soak with every packet
  authenticated.
* Not verified: any Windows/MSVC build, the GameNetworkingSockets adapter, behaviour on a real network.
