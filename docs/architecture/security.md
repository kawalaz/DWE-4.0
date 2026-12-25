# DWE security model (0.4.0, hardened in 0.4.1)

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
| State exhaustion by spoofed `Hello` floods (incl. saturating the limiter tables, 0.4.1) | **yes** (cookie, fixed-size admission) | yes | no | no |
| Reflection / amplification through the server | **yes** | yes | no | no |
| Injecting data, acks, Disconnect or Ping into a live session | **yes** (tag) | **yes** | **no** (it saw the key) | no |
| Forging the server's handshake replies to a connecting client | **yes** (nonce echo) | yes | no | no |
| Replaying recorded packets into a session (either direction) | yes | **yes** (packet number window) | **no** | no |
| Replaying recorded packets into a *later* session of the same endpoint | yes | **yes** (new keys) | yes | no |
| Keeping a dead peer "alive" with forged or replayed packets | **yes** | yes | no | no |
| Starving a victim by forging its address (0.4.1) | **yes** (per-session budget after the tag) | yes | no | no |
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
* **Admission control (0.4.1).** The source address of a datagram is forgeable until the sender has shown it receives traffic
  there, so nothing may be keyed by it in a table that can fill up or be exhausted. Therefore:
  1. A datagram is first checked for envelope magic and version, without state.
  2. From an endpoint **without a session** only a `Hello` is accepted; everything else is dropped on the spot.
  3. `Hello` is limited per endpoint in a **fixed-size table of token buckets indexed by a keyed hash** (HMAC-SHA-256 under a random
     secret): memory is constant, nothing is ever refused "because the table is full", and unrelated senders only share a bucket
     if they hash to the same slot. Globally the work is bounded by a cookie budget (100 000/s) and a new-session budget (1000/s).
  4. A packet for an **established session** is not limited per endpoint (that would let a forger spend the real owner's budget). It
     draws on a **global verification budget** (500 000 tag checks/s), which only bounds the CPU spent on cryptography.
  5. Only after the **tag has verified** do per-session buckets (200 packets/s, 256 KiB/s) apply: a forgery cannot consume them.
  6. Per-endpoint state (login attempts) exists only for endpoints that passed the cookie, i.e. real, reachable addresses.
* **Key management (0.4.1).**
  * **Randomness** comes straight from the system CSPRNG (`getrandom`, `BCryptGenRandom`, `arc4random_buf`) and every use checks
    for failure. Without it the server refuses to start; a login that cannot get a session key is rejected
    (`AuthenticationUnavailable`) *without* disturbing any existing session; a failed secret rotation keeps the current secret; a
    client refuses to connect rather than use a guessable nonce.
  * **Cookie secret rotation**: every 10 minutes by default; the previous secret stays valid for one cookie lifetime, so cookies
    issued just before a rotation survive it and nothing older does.
  * **Memory hygiene**: HMAC key schedules, session keys, the token secrets and the client's login token are overwritten with
    `secure_zero` when no longer needed (verified by a test that inspects freed storage; it caught a partial wipe).
  * **Login secrets**: read from a file (on POSIX it must not be accessible to group/others), from `DWE_AUTH_SECRET` or from the
    command line (visible in `ps`; discouraged). A secret shorter than 16 bytes is refused. **Rotation**: a retired secret can stay
    accepted (`accept_also`, `--auth-secret-previous`) while tokens signed with it are still in circulation (at most 4 secrets).

## Primitives and their status

SHA-256 and HMAC are implemented in `dwe_core/Crypto` and were checked against Python's `hashlib`/`hmac` on 18 056 random
inputs (all block-boundary lengths, keys from 0 to 200 bytes) plus FIPS 180-4 and RFC 4231 vectors. **They are not
audited and not hardened against side channels beyond avoiding secret-dependent branches and table lookups.** Randomness
comes from `std::random_device` (operating-system entropy on MSVC, libstdc++ and libc++). For production, put a vetted
library (libsodium, OpenSSL, the platform API) behind the same interface. Tag lengths: 64 bits per packet (forgery
probability 2^-64 per attempt), 128 bits for cookies and tokens.

## Inter-server identity boundary (0.9.0)

The DWHT handoff peer directory accepts a session identity only from `IAuthenticatedServerTransport`. This interface is a contract for a future mutually authenticated transport adapter; it is not itself a cryptographic implementation. The current DWEP UDP `Server` does not implement it, so no peer can be bound through the current transport. The directory fails closed when evidence is absent or refers to another session.

A production adapter must use a vetted TLS/mTLS or equivalent library, validate the certificate chain against configured trust roots, bind a certificate identity (for example a URI SAN) to the configured `ServerID`, enforce the correct client-auth usage, and apply certificate expiry, revocation and rotation policy. Do not treat an IP address, player token, DWHT `sender` field, or ordinary DWEP session as proof of server identity.

The in-tree SHA-256/HMAC implementation remains explicitly unaudited; this milestone deliberately does not build a new authentication protocol on top of it. Until a vetted authenticated transport is integrated and tested, inter-server handoff must remain disabled in production deployments.

The selected implementation is a separate TCP control plane using OpenSSL mutual TLS, not TLS layered over the datagram-oriented gameplay `ITransport`. With `DWE_WITH_MTLS=ON`, the optional adapter now configures client/server `SSL_CTX` objects for peer verification and exposes a registry that accepts a peer only after a completed TLS handshake, successful chain verification, both clientAuth/serverAuth EKUs and exact URI-SAN allow-list mapping to `ServerID`. It does not yet provide TCP sockets, handshake driving, stream framing, revocation checking or a production connection runtime. The current DWEP/UDP server remains unauthenticated as a server.

## Known limitations

* **Credentials travel in the clear.** A sniffer can read a login token. Tokens are short-lived and single-use, which only
  helps if the legitimate client uses its token first. Use an encrypted transport for real credentials.
* **The session key is sent in the clear** (see above). The same sniffer can then forge and replay.
* **No server authentication**: a client cannot tell the real server from an on-path impostor.
* **Floods still cost something, but no longer through a forgeable key.** A flood of forged `Hello`s beyond what the server (or the
  global cookie budget) can process delays *new* connections in proportion, because a forged first Hello cannot be told apart
  from a real one (a spoofed flood of 700 000 Hello/s let 95 of 100 newcomers connect with a median of 3.7 s; 2.1 million
  forged Hellos let 30 of 30 connect in 2.8 s median / 4.8 s worst). Forged session packets above the global verification budget
  are shed unverified and then also hit genuine session packets, in proportion; below it they cost the victim nothing (0.4.0
  starved a victim at 20 000 pps; now 100 of 100 genuine packets pass). Established sessions are otherwise not affected.
* A Hello-flood from a single real, reachable endpoint is limited per endpoint (4/s); a botnet of real addresses is not
  distinguishable from users and is handled by the global budgets only.
* A replayed *Hello* inside the cookie lifetime (10-20 s) can re-create an empty session for the genuine endpoint. It has
  no keys the attacker knows, carries no traffic and idles out after 15 s.
* A Disconnect retransmitted after the session was removed cannot be confirmed (the keys are gone); the client gives up
  after 2 s and closes anyway.
* A secret given as `--auth-secret HEX` is visible in process listings (use `--auth-secret-file` or `DWE_AUTH_SECRET`). On
  Windows the access permissions of a secret file are not inspected. The Windows branch of the random source was only
  type-checked against a self-written stub, never built or run.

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
* **0.4.1 resilience tests** (`dwe_admission_tests`, `dwe_keys_tests`, `dwe_resilience_tests`): the saturation and victim-exhaustion
  scenarios were first reproduced on 0.4.0 (legitimate new client refused after 70 000 forged packets; 2 of 100 victim packets
  accepted), then turned into regression tests; 1 000 000 forged Hellos/s with 2000 legitimate ones mixed in; 1 000 000 random
  datagrams that leave no state; fuzzed admission; 200 000 forged session packets with no effect on the victim; 2.1 million forged
  Hellos while 30 clients connect; the CPU bound (tag checks <= budget x time + burst); secret rotation under live traffic;
  random-source failure injection; zeroization; login-secret rotation; secret files and environment. 21 deliberate defects in this
  code (a per-endpoint limit before the tag, no verification budget, a one-slot table, an ignored salt, no rotation, a weak secret
  on RNG failure, no wiping, a world-readable key file, ...) are all detected.
* Not verified: any Windows/MSVC build, the GameNetworkingSockets adapter, behaviour on a real network.
