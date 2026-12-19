# Inter-server control plane

## Purpose and current status

The 0.9.0 milestone added DWHT framing and the fail-closed `IAuthenticatedServerTransport` identity contract. It did **not** add TLS, a TCP listener, server credentials or cross-process handoff. The current DWEP/UDP `Server` cannot authenticate another server and must not be used to bind handoff peers.

The next implementation is a dedicated TCP + mutual TLS (mTLS) control plane. This is separate from gameplay traffic:

- **Data plane:** existing DWEP over UDP (and experimental GNS) for player/gameplay sessions and replication.
- **Control plane:** dedicated TCP connections protected by OpenSSL mTLS for server identity, handoff coordination and other trusted server-to-server control messages.

Do not adapt TLS to the datagram-oriented `ITransport` interface. Its `send_to`/datagram contract does not model stream connections, partial I/O or peer lifecycle. See [ADR-0002](../decisions/ADR-0002-transport-abstraction.md) and [ADR-0007](../decisions/ADR-0007-mtls-control-plane.md).

## Authentication and identity

A control-plane peer becomes trusted only after all of the following succeed:

1. TLS handshake completes with client-certificate authentication required.
2. The certificate chain validates against configured trust roots.
3. The certificate is valid for client authentication and passes the configured expiry policy.
4. A URI SAN is parsed as the server identity and resolved through an explicit configured allow-list to exactly one `ServerID`.
5. The connection is registered as that identity; subsequent frames cannot change it.

A frame's sender field, source IP, DNS name, player token, DWEP session ID or successful player login is never an identity proof. Missing, ambiguous, malformed or mismatched certificate identity fails closed.

Certificate revocation and rotation need an explicit deployment policy. Until CRL/OCSP or an equivalent mechanism is implemented and tested, documentation must not imply that revoked certificates are rejected.

## Framing and resource bounds

TLS provides an ordered byte stream, not application message boundaries. The application protocol therefore needs a fixed header with a version and bounded payload length, followed by exactly that many bytes. The decoder must:

- handle partial header and payload reads;
- reject unsupported versions, unknown message kinds and lengths above the configured maximum before allocation;
- cap per-peer and global buffered bytes, pending frames and concurrent peers;
- apply read/write deadlines and bounded backpressure;
- close peers on protocol violations without allowing unbounded error responses.

DWHT can remain the logical handoff message schema where appropriate, but its current DWEP channel-size assumptions must be reviewed before reusing it over a stream. TLS record boundaries must never be treated as DWHT frame boundaries.

## Threading and handoff integration

Accept, TLS handshake, socket I/O and TLS shutdown must run away from the world simulation thread. Network workers validate framing and enqueue immutable authenticated events. The host drains those events on its serialized world/control-plane thread and invokes `RegionHandoffCoordinator` there.

Only the TLS adapter may create the authenticated peer assertion supplied to `IAuthenticatedServerTransport`. The current UDP transport continues to return no identity and therefore remains fail-closed.

## Build and verification plan

OpenSSL will be an optional dependency initially (for example `DWE_WITH_MTLS=OFF` by default), so existing default builds remain dependency-free. The optional target must use `find_package(OpenSSL COMPONENTS SSL Crypto)` and link the imported OpenSSL targets; do not write TLS or certificate-validation primitives in-house.

Required tests include:

- two independent processes with valid certificates from a test CA;
- missing client certificate and untrusted CA;
- wrong/missing URI SAN and SAN-to-`ServerID` mismatch;
- expired certificate and the configured revocation behavior;
- fragmented/partial stream reads and writes;
- malformed, truncated and oversized frames;
- slow-reader/backpressure and peer-limit behavior;
- disconnect during handshake, frame read and frame write;
- identity cleanup and reconnect requiring a new handshake.

A successful TLS handshake alone is not sufficient evidence for production readiness. Durable handoff ACKs, distributed ownership leases, consensus and crash recovery remain separate requirements.
