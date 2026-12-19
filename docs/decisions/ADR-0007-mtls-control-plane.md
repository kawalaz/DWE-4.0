# ADR-0007: Mutually authenticated inter-server control plane

**Status:** Accepted as the implementation direction; implementation pending.

## Context

The current `ITransport` API is deliberately datagram-oriented (`send_to` and `receive`) and serves the DWEP gameplay/session path. TLS is a reliable byte-stream protocol, and forcing it through this interface would blur datagram and connection semantics. The existing DWEP handshake also exposes session key material in cleartext and its player authenticator does not establish server identity.

Region handoff needs a trustworthy server identity before `RegionHandoffPeerDirectory` may bind a peer. The current `IAuthenticatedServerTransport` is only that identity boundary; no production adapter implements it.

## Decision

Add a separate server-to-server control-plane transport over TCP with mutual TLS using OpenSSL. Keep DWEP/UDP as the gameplay data plane. The TLS transport must implement `IAuthenticatedServerTransport` and expose a peer identity only after a successful mutual-TLS handshake and application identity validation.

The control-plane protocol will use a bounded, versioned length-prefixed frame format. It will not reuse DWEP packet framing or claim that TLS record boundaries correspond to application messages.

## Authentication requirements

- Require a client certificate on every inbound connection; no anonymous or server-only TLS mode.
- Validate the complete certificate chain against explicitly configured trust roots.
- Require the intended client-auth certificate usage / EKU.
- Extract a configured URI SAN identity and map it through an explicit allow-list to one `ServerID`; never trust a claimed ID in a frame, DNS name, IP address or player credential.
- Enforce TLS 1.2 minimum (prefer TLS 1.3 where available), secure library defaults, and fail closed on every verification error.
- Define certificate expiry, revocation and rotation operational policy before production use. Do not claim revocation checking unless a CRL/OCSP or equivalent policy is actually configured and tested.
- Do not use the in-tree SHA-256/HMAC implementation for transport authentication.

## Runtime and resource requirements

- Bound concurrent peers, queued bytes, frame size and per-peer work.
- Handle partial reads/writes, disconnects, timeouts and backpressure; TCP is a byte stream.
- Do not block the world simulation/control-plane thread on accept, handshake, reads or writes. Network workers enqueue validated events for serialized coordinator processing.
- Bind each authenticated connection to exactly one server identity for its lifetime. Reconnects require a fresh TLS handshake.
- A TLS connection authenticates a peer; it does not provide durable delivery, exactly-once handoff, consensus, lease durability or crash recovery.

## Consequences

- OpenSSL is an optional build dependency behind an explicit CMake option initially, preserving the default dependency-free build.
- The mTLS adapter is separate from `ITransport` and the player-facing `Server`.
- Integration tests must use generated test CA/server certificates and cover valid mutual authentication, missing client certificate, untrusted CA, SAN-to-ServerID mismatch, expired certificates, malformed/oversized frames, partial I/O, slow peers and disconnect cleanup.
- Production enablement is blocked until certificate lifecycle/revocation policy, platform CI and real two-process tests are complete.
