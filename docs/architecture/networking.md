# DWE Networking - Network Security 0.4.0 (on top of Network Reliability 0.3.0)

## Vertical slice

1. DWEP v3 packets are serialized and validated (`dwe_core`), see `docs/protocols/dwep-v3.md`; handshake messages carry a cookie and nonce, session packets carry a packet number and tag.
2. `ITransport` carries datagrams: `UdpTransport` (default), `SimTransport` (deterministic simulator),
   `LossyTransport` (decorator), `GnsTransport` (experimental).
3. `Server` owns a transport and a `ConnectionManager`; `ClientConnection` is the matching client.
4. Per datagram: **admission** (envelope check; unknown endpoints may only send Hello, limited in a fixed-size salted table; session packets draw on a global verification budget; nothing is keyed by an unverified address) -> parse -> (Hello: cookie -> login) | (session packet: endpoint -> tag -> per-session limits -> replay window) -> channel handling -> application.
5. Each session owns a `ChannelManager`: three delivery mechanisms over seven channels, with acks, retransmission,
   sequence tracking, RTT estimation (see `reliability.md`).
6. Timers (`update`) flush acks, send queued messages, retransmit, fail dead sessions and expire idle ones.

## Boundaries

* `ITransport` is the gameplay data-plane seam. It is intentionally datagram-oriented; connection-oriented transports map connections to
  endpoints internally (ADR-0004). `tune_buffers()` is an optional hint (server receive queue size).
* Trusted server-to-server control traffic is a separate TCP + mTLS control plane, not an `ITransport` implementation. TLS is a byte stream with peer lifecycle and partial-I/O semantics; see `docs/architecture/inter-server-control-plane.md` and ADR-0007.
* `ConnectionManager` owns session lifecycle, rate limits and the per-session channel state. It does not do I/O and does
  not read a clock: `now` is always a parameter. Application data comes out of `process()` as `result.delivered` and
  goes in through `send()`; what the application does with it (the demo server echoes it) lives in `Server`.
* The protocol state machines are deterministic, which is what makes the simulator, the mutation checks and the
  seeded soak tests possible.

## Rules (carried forward)

* Treat every datagram as untrusted input; validate envelope, type, length, channel, session and endpoint first.
* Keep complete datagrams at or below 1200 bytes; never truncate.
* Everything is bounded: queues, windows, buffers, tracked endpoints, sessions.
* Never answer reply-class messages or rate-limited datagrams.
* Keep the authoritative server independent from Unreal Engine.

## Important current limitations

* No fragmentation, no congestion control, **no encryption or server authentication on the DWEP gameplay data plane** (cookies, player login interface, packet tags and replay protection exist; see `security.md`). The inter-server mTLS control plane is specified but not implemented.
* The session key travels in the clear: protection holds against attackers who cannot read the traffic.
* Session IDs are identifiers, not credentials.
* Single-threaded receive loop; the timer scan is O(sessions) every 5 ms.
* The GNS adapter is unverified.

## Planned next steps

1. Implement the separate TCP + OpenSSL mTLS server control plane (ADR-0007), including certificate identity mapping and bounded stream framing.
2. Add two-process integration tests for mutual authentication, invalid certificates, framing, backpressure and disconnect cleanup.
3. Keep DWEP/UDP gameplay security work separate; its current handshake still exposes session key material and is not protected against an on-path attacker.
4. Verify and benchmark the GNS adapter against UDP; optionally use GNS's own reliability and encryption.
5. Add durable ownership leases, cross-server recovery and distributed fencing/consensus before production region handoff.
