# Inter-server control plane

## Purpose and current status

The 0.9.0 milestone added DWHT framing and the fail-closed `IAuthenticatedServerTransport` identity contract. The optional `DWE_WITH_MTLS` implementation provides OpenSSL client/server context configuration, a verified peer registry, a non-blocking TCP/TLS connection primitive and (on the current feature branch) a bounded framed control channel. The registry accepts identity only after a completed TLS handshake, successful chain verification, both `clientAuth` and `serverAuth` EKUs, and exactly one URI SAN mapped by an explicit allow-list. The current DWEP/UDP `Server` still cannot authenticate another server and must not be used to bind handoff peers. A listener, multi-peer manager and production control-plane service do not exist yet.

`OpenSslMtlsConnection` is now on master. It owns an already-connected `TcpSocket`, drives `SSL_do_handshake` incrementally, exposes non-blocking TLS read/write/shutdown steps, and uses a custom OpenSSL BIO backed by `TcpSocket`. The custom BIO avoids passing a 64-bit Windows `SOCKET` through OpenSSL's `SSL_set_fd(int)` interface. It can bind the verified peer identity to `OpenSslMtlsPeerRegistry` after handshake and unbind it when the connection closes. The current feature branch adds `OpenSslMtlsControlChannel`, which applies bounded DWSC frame encoding/decoding and a capped outbound queue over this TLS stream. Neither class is a listener or a complete multi-peer control-plane service.

The next implementation is a dedicated TCP + mutual TLS (mTLS) control plane. This is separate from gameplay traffic:

- **Data plane:** existing DWEP over UDP (and experimental GNS) for player/gameplay sessions and replication.
- **Control plane:** dedicated TCP connections protected by OpenSSL mTLS for server identity, handoff coordination and other trusted server-to-server control messages.

Do not adapt TLS to the datagram-oriented `ITransport` interface. Its `send_to`/datagram contract does not model stream connections, partial I/O or peer lifecycle. See [ADR-0002](../decisions/ADR-0002-transport-abstraction.md) and [ADR-0007](../decisions/ADR-0007-mtls-control-plane.md).

## Authentication and identity

A control-plane peer becomes trusted only after all of the following succeed:

1. TLS handshake completes with client-certificate authentication required.
2. The certificate chain validates against configured trust roots.
3. The certificate is valid for both client and server authentication (`clientAuth` and `serverAuth` EKUs) and passes OpenSSL's configured chain/expiry validation.
4. A URI SAN is parsed as the server identity and resolved through an explicit configured allow-list to exactly one `ServerID`.
5. The connection is registered as that identity; subsequent frames cannot change it.

A frame's sender field, source IP, DNS name, player token, DWEP session ID or successful player login is never an identity proof. Missing, ambiguous, malformed or mismatched certificate identity fails closed.

Certificate revocation and rotation need an explicit deployment policy. CRL/OCSP checking is not implemented; do not assume revoked certificates are rejected. The caller must use the provided context configuration methods and must call `bind_after_handshake` only after a successful `SSL_accept`/`SSL_connect`.

## Framing and resource bounds

TLS provides an ordered byte stream, not application message boundaries. `ServerControlFrameCodec` now defines a fixed 12-byte header with magic, version, kind, reserved flags and bounded payload length. `ServerControlFrameDecoder` incrementally accepts partial and coalesced stream reads. The decoder must:

- handle partial header and payload reads (implemented by the incremental decoder);
- reject unsupported versions, unknown message kinds and lengths above the configured maximum before allocation (implemented);
- cap per-peer and global buffered bytes, pending frames and concurrent peers (the decoder caps frame size and frames emitted per feed; the current TLS control channel caps each connection's outbound frame count and queued bytes; global accounting and concurrent-peer limits remain pending);
- apply read/write deadlines and bounded backpressure;
- close peers on protocol violations without allowing unbounded error responses.

DWHT can remain the logical handoff message schema where appropriate, but its current DWEP channel-size assumptions must be reviewed before reusing it over a stream. TLS record boundaries must never be treated as DWHT frame boundaries.

## Threading and handoff integration

Accept, TLS handshake, socket I/O and TLS shutdown must run away from the world simulation thread. Network workers validate framing and enqueue immutable authenticated events. The host drains those events on its serialized world/control-plane thread and invokes `RegionHandoffCoordinator` there.

Only the TLS adapter may create the authenticated peer assertion supplied to `IAuthenticatedServerTransport`. The current UDP transport continues to return no identity and therefore remains fail-closed.

## Build and verification plan

OpenSSL is optional (`DWE_WITH_MTLS=OFF` by default), so existing default builds remain dependency-free. The optional `dwe_mtls` target uses `find_package(OpenSSL 1.1.1 COMPONENTS SSL Crypto)` and imported targets. `OpenSslMtlsPeerRegistry` configures mutual peer verification and maps a verified URI SAN to `ServerID`. The branch-local `OpenSslMtlsConnection` owns a connected TCP socket and SSL session, but listener management, DNS/configuration lifecycle, handshake deadlines, connection limits, bounded application queues, and event delivery are still pending.

Required tests include:

- two independent processes with valid certificates from a test CA (including both required EKUs);
- missing client certificate and untrusted CA;
- wrong/missing URI SAN and SAN-to-`ServerID` mismatch;
- expired certificate and the configured revocation behavior;
- fragmented/partial stream reads and writes;
- malformed, truncated and oversized frames;
- slow-reader/backpressure and peer-limit behavior;
- disconnect during handshake, frame read and frame write;
- identity cleanup and reconnect requiring a new handshake.

A successful TLS handshake alone is not sufficient evidence for production readiness. Durable handoff ACKs, distributed ownership leases, consensus and crash recovery remain separate requirements.
