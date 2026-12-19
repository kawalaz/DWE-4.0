# Inter-server control plane

## Purpose and current status

The 0.9.0 milestone added DWHT framing and the fail-closed `IAuthenticatedServerTransport` identity contract. The optional `DWE_WITH_MTLS` implementation provides OpenSSL client/server context configuration, a verified peer registry, a non-blocking TCP/TLS connection primitive, a bounded framed control channel and a multi-peer control-plane manager supporting inbound listeners and outbound dials. The registry accepts identity only after a completed TLS handshake, successful chain verification, both `clientAuth` and `serverAuth` EKUs, and exactly one URI SAN mapped by an explicit allow-list. The current DWEP/UDP `Server` still cannot authenticate another server and must not be used to bind handoff peers. The manager accepts inbound peers and initiates outbound non-blocking TCP connections, applies connect/handshake deadlines and peer/queue/event limits, verifies the dial target against the authenticated URI-SAN-to-ServerID mapping, and emits authenticated immutable events. Production host integration remains pending. A bounded `ControlPlaneService` owns the manager on one dedicated I/O thread, accepts connect/send commands bounded by both item count and aggregate retained bytes (default 1024 commands and 8 MiB across queued and in-flight commands), and exposes a bounded FIFO event drain. Oversized outbound frames are rejected before entering the command queue. Its event capacity reserves one worst-case manager poll batch plus one full command batch so command rejection and lifecycle/frame events are not silently dropped under backpressure. Command submission returns whether a command entered the bounded queue, not whether the network operation succeeded; immediate dial rejection is emitted as `CommandRejected`, pre-authentication session failure as `PeerConnectFailed`, and loss of an authenticated session as `PeerDisconnected`. Commands still queued when the worker observes shutdown are cancelled; a batch already claimed by the worker may finish before shutdown completes. Unexpected worker exceptions terminate the service, close the manager on the I/O thread, and publish a `WorkerFailed` event when event capacity permits. The service is terminal after `stop()` (including stop-before-start) and must be reconstructed to restart. The listener must be configured before starting the service. The service now owns desired outbound peer endpoints and active desired-peer session tracking on its I/O thread, and integrates the deterministic per-peer capped exponential reconnect policy with bounded jitter and a default budget of ten retries (zero explicitly opts into unlimited retries). A successful `connect_peer()` command establishes a desired peer: authenticated disconnects schedule a retry, successful reauthentication resets retry history, and exhausted retry budgets stop further attempts. The manager emits `PeerConnectFailed` for outbound sessions that fail before authentication, including the expected `ServerID` and a conservative retryability classification: TCP connect failure/timeout, temporary peer-capacity exhaustion and TLS handshake timeout are retryable, while TLS/protocol/identity validation failures are permanent. Inbound unauthenticated failures do not create outbound retry events. The desired peer set is bounded by the manager peer limit and a separate 1 MiB default retained-endpoint budget (configurable via `max_desired_peer_bytes`), and is cleared during service shutdown.

`OpenSslMtlsConnection` is now on master. It owns an already-connected `TcpSocket`, drives `SSL_do_handshake` incrementally, exposes non-blocking TLS read/write/shutdown steps, and uses a custom OpenSSL BIO backed by `TcpSocket`. The custom BIO avoids passing a 64-bit Windows `SOCKET` through OpenSSL's `SSL_set_fd(int)` interface. It can bind the verified peer identity to `OpenSslMtlsPeerRegistry` after handshake and unbind it when the connection closes. `OpenSslMtlsControlChannel` applies bounded DWSC framing and a capped per-peer outbound queue. `OpenSslMtlsControlPlane` owns an optional non-blocking listener and a bounded set of inbound/outbound peers; outbound peers complete TCP connect before starting the client-side TLS handshake. It binds verified identities, checks outbound targets against the expected `ServerID`, pumps frames and exposes authenticated events. The caller supplies separate server/client SSL contexts when outbound dialing is required. `TcpSocket::connect` performs synchronous DNS resolution, so `connect_peer` must run on the dedicated control-plane I/O owner thread and never on the world simulation thread. `ControlPlaneService` applies reconnect policy and exposes an asynchronous `remove_peer(ServerID)` command; explicit removal closes the current session, forgets retry state, and emits `PeerRemoved` without treating the administrative close as an unexpected disconnect. The host still owns event consumption, configuration reload, and coordinated shutdown. The service exposes a thread-safe `health()` snapshot with lifecycle/worker status, uptime, command/event queue counts and retained byte counts, plus the last published desired/active peer counts, reconnect operational metrics, and worker-failure diagnostic. `reconnect_attempts` is a cumulative count of actual retry dials dispatched (not initial connection attempts); `successful_reauthentications` is cumulative and counts a successful authentication only when that peer had prior retry history; `scheduled_retries` and `peers_with_exhausted_retries` are current gauges. The service also exposes `peer_health()`, a sorted thread-safe snapshot of each desired outbound peer: `Connecting`, `Connected`, `RetryScheduled`, `RetryExhausted`, or `Failed`, with current session ID, retry count, and remaining backoff. The snapshot is published by the I/O owner thread and copied under the service mutex; it is cleared when the service shuts down. `Failed` means the desired peer has neither an active session nor a scheduled/exhausted retry (for example, a permanent dial/identity failure); the host remains responsible for alerting and remediation. The snapshot does not expose manager internals or make health decisions for the host. Each desired peer snapshot also retains bounded diagnostic counters for authenticated disconnects, pre-authentication connection failures, and heartbeat timeouts, plus the latest failure category, retryability, a short diagnostic message, and its age. These are worker-published snapshots, not a durable audit log; counters and history reset when the service is reconstructed. Pre-authentication outbound failures carry a structured `ControlPlaneFailureReason` and bounded diagnostic text. The event also preserves the OpenSSL SSL error class, OpenSSL error-queue code, native socket error, and X.509 certificate verification result where available. Reasons distinguish TCP connect failure/timeout, TLS handshake failure/timeout, certificate-chain verification, peer-certificate policy, URI-SAN/ServerID identity validation, heartbeat timeout, protocol/framing failure, and transport closure. These values are copied into the thread-safe per-peer health snapshot and host event stream. Authenticated protocol violations are not automatically retried; transient transport loss and heartbeat timeout continue through the bounded reconnect policy. OpenSSL error codes are diagnostic identifiers, not a substitute for logging peer endpoint and certificate lifecycle; secrets and certificate/private-key contents are never included.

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

CRL-based certificate revocation is supported by `OpenSslMtlsConfig::revocation_list_file`. When configured, the PEM CRL bundle is loaded into the OpenSSL certificate store and `X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL` are enabled for both client and server contexts. A missing, unreadable or invalid CRL prevents context configuration; a peer whose certificate appears in the verified chain's applicable CRL is rejected during TLS verification. Deployments must keep CRLs current and publish a complete CRL set for the issuing CAs in the chain. CRL checking is opt-in when the path is empty, so deployments that require revocation must configure it on both contexts. OCSP is not implemented. Contexts are configured at creation time; there is no live CRL/context reload or automatic termination of already-authenticated sessions yet. To apply a new CRL, the host must coordinate replacement of contexts and reconnect peers; a dedicated atomic rotation lifecycle remains future work. The caller must use the provided context configuration methods and must call `bind_after_handshake` only after a successful `SSL_accept`/`SSL_connect`.

### TLS context rotation

The control-plane manager supports an owner-thread-only context swap through `OpenSslMtlsControlPlane::rotate_contexts`, and `ControlPlaneService::rotate_tls_contexts` exposes it as a bounded asynchronous command for producers. A replacement server context must continue to require client certificates; a replacement client context must verify the remote peer and contain a matching local certificate/private key. Passing `nullptr` for one direction preserves that direction's current context, allowing one side to rotate independently. The service retains references as soon as the command is admitted, and the manager acquires its own references before publishing the new pointers, so a failed rotation leaves the previous contexts unchanged. New inbound connections and outbound dials use the replacement contexts. Already-created TLS sessions retain their original OpenSSL context and continue without being interrupted; rotation does not itself force reauthentication or terminate sessions. The service reports completion with `TlsContextsRotated` or failure with `CommandRejected`. The caller may release its own context references once `rotate_tls_contexts` returns. When a replacement client context is supplied, the worker snapshots the exact authenticated sessions for desired outbound peers and schedules those sessions for graceful retirement after `ControlPlaneServiceLimits::tls_rotation_grace_period` (default 30 seconds, bounded to at most five minutes). At the deadline it rechecks both the ServerID and exact SessionId, removes the session from heartbeat monitoring, starts bounded TLS `close_notify`, and lets the existing reconnect policy dial with the new client context. A repeated rotation refreshes the deadline for sessions not already retiring. The pending-retirement table is bounded by the desired-peer set and is cleared on peer removal, disconnect, or shutdown. A server-context-only rotation does not retire outbound sessions. Existing inbound sessions are not enumerated or forcibly retired by this service; remote desired-peer services must reconnect them, so this is not fleet-wide or zero-downtime rotation. Do not call the manager method from producer or simulation threads.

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


## TLS context rotation and session retirement

The manager can replace its server and/or client `SSL_CTX` references on the I/O owner thread. The service currently exposes this as an asynchronous command and reports completion through `TlsContextsRotated`. New TLS handshakes use the replacement context; established `SSL` objects retain their original context and remain connected.

**Context replacement does not currently retire or reauthenticate established sessions.** In particular, the existing `OpenSslMtlsControlPlane::close_peer()` is an immediate administrative removal: it closes the TLS connection and clears the peer state. It does not drive the non-blocking TLS shutdown state machine to completion or guarantee delivery of TLS `close_notify`. Therefore it must not be described as graceful TLS session retirement.

A safe follow-up must first add a bounded, non-blocking TLS shutdown lifecycle to the connection/channel/manager:
- mark a peer as retiring and stop accepting new application frames for it;
- drive `SSL_shutdown()` over subsequent I/O polls, preserving WANT_READ/WANT_WRITE behavior;
- enforce a finite shutdown deadline and close the socket on completion, peer EOF, fatal error, or timeout;
- keep peer/session accounting and registry unbinding correct throughout the closing state;
- ensure shutdown work is bounded per poll and cannot starve active peers;
- define whether queued outbound frames are drained or discarded before close, with an explicit byte/time cap.

Only after that primitive exists should context rotation gain a retirement grace period. The service should snapshot the exact pre-rotation session IDs (not just ServerIDs), so a replacement session authenticated during the grace period is never accidentally retired. Outbound desired peers can be redialed through the existing reconnect policy after the old session closes. Inbound peers cannot be forced to reconnect by this process; the remote server must detect closure and apply its own desired-peer retry policy.

Do not claim zero-downtime/fleet-wide reauthentication, atomic certificate rollover, or graceful retirement until the shutdown state machine and its failure/timeout tests are implemented.


### Bounded TLS session retirement primitive

The manager now exposes `retire_peer(session)` for authenticated sessions. It marks the peer as retiring, rejects further application queueing, discards already queued application frames, and advances the TLS `close_notify` exchange non-blockingly from subsequent `poll()` calls. The default shutdown deadline is five seconds and is configurable through `OpenSslMtlsControlPlaneLimits::shutdown_timeout`, with a hard upper bound of one minute. On completion, TLS shutdown failure, or deadline expiry, the manager removes the peer and emits `PeerDisconnected` with `AdministrativeShutdown`; deadline expiry force-closes the socket.

`close_peer()` remains an immediate administrative close and is not graceful. Service-level orchestration, rotation grace periods, and automatic desired-peer retirement are not implemented yet. The primitive does not promise that queued application frames are delivered: they are explicitly discarded when retirement begins.


The service also exposes `ControlPlaneService::retire_peer(ServerID)` for a registered desired outbound peer. The worker accepts retirement only when that peer has an authenticated active session, removes it from heartbeat monitoring, and delegates to the manager. It emits `PeerRetirementStarted` when the close begins and `PeerRetired` after the manager completes or force-closes the TLS shutdown. The existing reconnect policy then schedules a fresh outbound dial. Unknown, connecting, or unauthenticated desired peers are rejected. This API currently covers desired outbound peers only; inbound session retirement and rotation-triggered fleet orchestration remain future work.


While a desired outbound session is in its TLS shutdown phase, `ControlPlaneService::peer_health()` reports the peer as `Retiring` rather than `Connected`. Once the disconnect event is processed, the retiring marker is cleared and the normal retry state is published.


A clean inbound TLS `close_notify` is also handled symmetrically: the receiving manager preserves the SSL object, stops application traffic, and sends its own `close_notify` through the same bounded poll-driven shutdown path. It does not treat an orderly TLS close as an abrupt transport EOF. If the reciprocal exchange cannot finish before the configured deadline, the peer is force-closed. A TCP EOF without a TLS close_notify remains a transport failure, not a graceful retirement.


The reciprocal shutdown path also handles a close notification first observed by a pending TLS application write: the SSL object is preserved and the manager switches to shutdown rather than prematurely freeing the connection.
