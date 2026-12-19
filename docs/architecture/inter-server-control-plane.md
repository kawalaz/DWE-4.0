# Inter-server control plane

## Purpose and current status

The 0.9.0 milestone added DWHT framing and the fail-closed `IAuthenticatedServerTransport` identity contract. The optional `DWE_WITH_MTLS` implementation provides OpenSSL client/server context configuration, a verified peer registry, a non-blocking TCP/TLS connection primitive, a bounded framed control channel and a multi-peer control-plane manager supporting inbound listeners and outbound dials. The registry accepts identity only after a completed TLS handshake, successful chain verification, both `clientAuth` and `serverAuth` EKUs, and exactly one URI SAN mapped by an explicit allow-list. The current DWEP/UDP `Server` still cannot authenticate another server and must not be used to bind handoff peers. The manager accepts inbound peers and initiates outbound non-blocking TCP connections, applies connect/handshake deadlines and peer/queue/event limits, verifies the dial target against the authenticated URI-SAN-to-ServerID mapping, and emits authenticated immutable events. Production host integration remains pending. A bounded `ControlPlaneService` owns the manager on one dedicated I/O thread, accepts connect/send commands bounded by both item count and aggregate retained bytes (default 1024 commands and 8 MiB across queued and in-flight commands), and exposes a bounded FIFO event drain. Oversized outbound frames are rejected before entering the command queue. Its event capacity reserves one worst-case manager poll batch plus one full command batch so command rejection and lifecycle/frame events are not silently dropped under backpressure. Command submission returns whether a command entered the bounded queue, not whether the network operation succeeded; immediate dial rejection is emitted as `CommandRejected`, pre-authentication session failure as `PeerConnectFailed`, and loss of an authenticated session as `PeerDisconnected`. Commands still queued when the worker observes shutdown are cancelled; a batch already claimed by the worker may finish before shutdown completes. Unexpected worker exceptions terminate the service, close the manager on the I/O thread, and publish a `WorkerFailed` event when event capacity permits. The service is terminal after `stop()` (including stop-before-start) and must be reconstructed to restart. The listener must be configured before starting the service. The service now owns desired outbound peer endpoints and active desired-peer session tracking on its I/O thread, and integrates the deterministic per-peer capped exponential reconnect policy with bounded jitter and a default budget of ten retries (zero explicitly opts into unlimited retries). A successful `connect_peer()` command establishes a desired peer: authenticated disconnects schedule a retry, successful reauthentication resets retry history, and exhausted retry budgets stop further attempts. The manager emits `PeerConnectFailed` for outbound sessions that fail before authentication, including the expected `ServerID` and a conservative retryability classification: TCP connect failure/timeout, temporary peer-capacity exhaustion and TLS handshake timeout are retryable, while TLS/protocol/identity validation failures are permanent. Inbound unauthenticated failures do not create outbound retry events. The desired peer set is bounded by the manager peer limit and a separate 1 MiB default retained-endpoint budget (configurable via `max_desired_peer_bytes`), and is cleared during service shutdown.

`OpenSslMtlsConnection` is now on master. It owns an already-connected `TcpSocket`, drives `SSL_do_handshake` incrementally, exposes non-blocking TLS read/write/shutdown steps, and uses a custom OpenSSL BIO backed by `TcpSocket`. The custom BIO avoids passing a 64-bit Windows `SOCKET` through OpenSSL's `SSL_set_fd(int)` interface. It can bind the verified peer identity to `OpenSslMtlsPeerRegistry` after handshake and unbind it when the connection closes. `OpenSslMtlsControlChannel` applies bounded DWSC framing and a capped per-peer outbound queue. `OpenSslMtlsControlPlane` owns an optional non-blocking listener and a bounded set of inbound/outbound peers; outbound peers complete TCP connect before starting the client-side TLS handshake. It binds verified identities, checks outbound targets against the expected `ServerID`, pumps frames and exposes authenticated events. The caller supplies separate server/client SSL contexts when outbound dialing is required. `TcpSocket::connect` performs synchronous DNS resolution, so `connect_peer` must run on the dedicated control-plane I/O owner thread and never on the world simulation thread. `ControlPlaneService` applies reconnect policy and exposes an asynchronous `remove_peer(ServerID)` command; explicit removal closes the current session, forgets retry state, and emits `PeerRemoved` without treating the administrative close as an unexpected disconnect. The host still owns event consumption, configuration reload, and coordinated shutdown. The service exposes a thread-safe `health()` snapshot with lifecycle/worker status, uptime, command/event queue counts and retained byte counts, plus the last published desired/active peer counts, reconnect operational metrics, and worker-failure diagnostic. `reconnect_attempts` is a cumulative count of actual retry dials dispatched (not initial connection attempts); `successful_reauthentications` is cumulative and counts a successful authentication only when that peer had prior retry history; `scheduled_retries` and `peers_with_exhausted_retries` are current gauges. The service also exposes `peer_health()`, a sorted thread-safe snapshot of each desired outbound peer: `Connecting`, `Connected`, `RetryScheduled`, `RetryExhausted`, or `Failed`, with current session ID, retry count, and remaining backoff. The snapshot is published by the I/O owner thread and copied under the service mutex; it is cleared when the service shuts down. `Failed` means the desired peer has neither an active session nor a scheduled/exhausted retry (for example, a permanent dial/identity failure); the host remains responsible for alerting and remediation. The snapshot does not expose manager internals or make health decisions for the host. Each desired peer snapshot also retains bounded diagnostic counters for authenticated disconnects, pre-authentication connection failures, and heartbeat timeouts, plus the latest failure category, retryability, a short diagnostic message, and its age. These are worker-published snapshots, not a durable audit log; counters and history reset when the service is reconstructed. Pre-authentication failures are classified by retryability, but the manager does not yet expose detailed TLS alert/certificate-verification reasons.

The implemented transport foundation is a dedicated TCP + mutual TLS (mTLS) control plane. It is separate from gameplay traffic:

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
- cap per-peer and global buffered bytes, pending frames and concurrent peers (the decoder caps frame size and frames emitted per feed; the TLS control channel caps each connection's outbound frame count and queued bytes; the manager adds global outbound-byte, concurrent-peer, accept-rate, handshake-time and per-poll inbound-event limits);
- enforce TCP connect and TLS handshake deadlines plus bounded read-side event backpressure with per-poll frame budgets and resumable per-peer input buffering (implemented by the manager); idle/read/write deadlines and a fully supervised backpressure policy remain pending;
- close peers on protocol violations without allowing unbounded error responses.

DWHT can remain the logical handoff message schema where appropriate, but its current DWEP channel-size assumptions must be reviewed before reusing it over a stream. TLS record boundaries must never be treated as DWHT frame boundaries.

## Threading and handoff integration

Accept, TLS handshake, socket I/O and TLS shutdown must run away from the world simulation thread. Network workers validate framing and enqueue immutable authenticated events. The host drains those events on its serialized world/control-plane thread and invokes `RegionHandoffCoordinator` there.

Only the TLS adapter may create the authenticated peer assertion supplied to `IAuthenticatedServerTransport`. The current UDP transport continues to return no identity and therefore remains fail-closed.

## Build and verification plan

OpenSSL is optional (`DWE_WITH_MTLS=OFF` by default), so existing default builds remain dependency-free. The optional `dwe_mtls` target uses `find_package(OpenSSL 1.1.1 COMPONENTS SSL Crypto)` and imported targets. `OpenSslMtlsPeerRegistry` configures mutual peer verification and maps a verified URI SAN to `ServerID`. `OpenSslMtlsConnection` owns one connected TCP socket and SSL session. `OpenSslMtlsControlPlane` adds inbound listening, outbound dialing, connect/handshake deadlines, expected-identity checks, peer limits, bounded outbound accounting and bounded event delivery. The service provides bounded command/event queues, dedicated-thread lifecycle management, reconnect supervision with thread-safe retry metrics, and explicit desired-peer removal; production host integration, alert thresholds, and coordinated operational supervision remain pending.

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


### ControlPlaneService event memory bound
- Added ControlPlaneServiceLimits::max_event_bytes (default 8 MiB), accounting for retained event object storage, frame payload buffer capacity, and bounded message capacity.
- Startup validates that the event budget can reserve the worst-case command rejection batch (512-byte bounded diagnostics), one manager poll batch (max_event_bytes_per_poll plus manager/service event object overheads), and one worker-failure event. Count capacity is validated for the same worst-case event batches.
- Manager poll results are converted and accounted as a complete batch before insertion; no partial event batch is intentionally enqueued when the calculated budget is exceeded.
- Command and event accounting uses retained string/vector capacities rather than logical sizes, preventing large preallocated buffers with small contents from bypassing the limits.
- This bounds service-retained event memory and the manager poll batch reservation, not allocator bookkeeping or unrelated OpenSSL/socket buffers.


### Heartbeat and peer liveness\n\nThe service now consumes `Heartbeat` frames internally for every authenticated inbound or outbound session. The payload is exactly 9 bytes: a message type byte (`0` = ping, `1` = pong) followed by a non-zero 64-bit big-endian sequence number. Each peer may have one outstanding ping; a pong must match its sequence, and replayed/non-increasing remote ping sequences are rejected. The default heartbeat interval is 5 seconds and the response timeout is 15 seconds; both are configurable, the timeout must exceed the interval, and monitor capacity must cover the manager peer limit. The worker sends pings, answers valid pings, consumes matching pongs, and closes peers on malformed/unexpected heartbeat frames or missed pong deadlines. A liveness timeout becomes a normal authenticated disconnect and therefore enters the existing outbound reconnect policy. Heartbeat frames are not forwarded to the host event queue, and `ControlPlaneService::queue()` rejects host-submitted Heartbeat frames because that kind is reserved for liveness. Event count/byte reservations include up to one additional timeout event per peer. This is application-level liveness detection; it does not replace TCP/TLS error handling or durable control-plane acknowledgements.

## Queue diagnostics

`ControlPlaneServiceHealth` also exposes lifetime command-admission and worker-side command-execution rejection counters, plus event-queue count and retained-byte high-water marks. Admission rejections include commands refused because the service is not accepting work or because configured command count/byte limits are exhausted. Execution rejections count commands accepted into the queue but rejected by the I/O worker (for example, an unknown desired peer removal or a failed outbound setup). Event high-water marks report the maximum observed queued event count and accounted retained event bytes since service construction; they are diagnostic peaks, not current usage or hard limits. The existing current queue count/byte fields remain the authoritative instantaneous measurements.
