#pragma once

#include "dwe/world/OpenSslMtlsControlPlane.h"
#include "dwe/world/ControlPlaneHeartbeat.h"
#include "dwe/world/OutboundPeerReconnectPolicy.h"
#include "dwe/world/AuthenticatedServerTransport.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <variant>
#include <vector>

namespace dwe::world {

struct ControlPlaneServiceLimits {
    std::size_t command_capacity{1024};
    // Aggregate retained string/vector buffer capacities across queued and in-flight commands.
    std::size_t max_command_bytes{8u * 1024u * 1024u};
    // Aggregate retained endpoint strings and map-entry overhead for desired outbound peers.
    std::size_t max_desired_peer_bytes{1u * 1024u * 1024u};
    // Must fit manager events plus one heartbeat-timeout event per peer: max_events + 3 * max_peers.
    std::size_t event_capacity{4096};
    // Aggregate retained event memory, including frame payloads and bounded messages.
    std::size_t max_event_bytes{8u * 1024u * 1024u};
    std::chrono::milliseconds poll_interval{2};
    // Grace period before authenticated sessions are retired after context rotation.
    std::chrono::milliseconds tls_rotation_grace_period{30000};
    ControlPlaneHeartbeatLimits heartbeat{};
    OutboundPeerReconnectLimits reconnect{};
};

enum class ControlPlaneServiceEventKind : std::uint8_t {
    PeerAuthenticated,
    FrameReceived,
    PeerDisconnected,
    PeerConnectFailed,
    CommandRejected,
    WorkerFailed,
    PeerRemoved,
    TlsContextsRotated,
    PeerRetirementStarted,
    PeerRetired
};

struct ControlPlaneServiceEvent {
    ControlPlaneServiceEventKind kind{ControlPlaneServiceEventKind::CommandRejected};
    dwe::core::SessionId session{0};
    ServerID server{};
    ServerControlFrame frame{};
    std::string message;
    bool retryable{false};
    ControlPlaneFailureReason failure_reason{ControlPlaneFailureReason::None};
    int ssl_error{0};
    int native_error{0};
    unsigned long openssl_error{0};
    long certificate_verify_result{X509_V_OK};
};

// Point-in-time, thread-safe operational snapshot. Queue counts/bytes are retained
// resource measurements; desired/active peer counts describe the last worker publish.
enum class ControlPlanePeerState : std::uint8_t {
    Connecting,
    Connected,
    Retiring,
    RetryScheduled,
    RetryExhausted,
    Failed
};

enum class ControlPlanePeerFailureKind : std::uint8_t {
    None,
    ConnectionLost,
    ConnectFailed,
    HeartbeatTimeout,
    TlsHandshake,
    CertificateVerification,
    PeerCertificate,
    PeerIdentity,
    TcpConnect,
    Timeout,
    ResourceLimit,
    Protocol,
    TransportClosed,
    AdministrativeShutdown
};

struct ControlPlanePeerHealth {
    ServerID server{};
    ControlPlanePeerState state{ControlPlanePeerState::Failed};
    dwe::core::SessionId session{0};
    std::uint32_t retry_attempts{0};
    std::chrono::milliseconds retry_in{0};
    std::uint64_t disconnect_count{0};
    std::uint64_t connect_failure_count{0};
    std::uint64_t heartbeat_timeout_count{0};
    ControlPlanePeerFailureKind last_failure{ControlPlanePeerFailureKind::None};
    ControlPlaneFailureReason last_failure_reason{ControlPlaneFailureReason::None};
    int last_ssl_error{0};
    int last_native_error{0};
    unsigned long last_openssl_error{0};
    long last_certificate_verify_result{X509_V_OK};
    bool last_failure_retryable{false};
    std::chrono::milliseconds last_failure_age{0};
    std::string last_failure_message;
};

struct ControlPlaneServiceHealth {
    bool started{false};
    bool stopping{false};
    bool stopped{false};
    bool worker_exited{false};
    bool worker_failed{false};
    std::size_t queued_commands{0};
    std::size_t pending_commands{0};
    std::size_t pending_command_bytes{0};
    std::size_t queued_events{0};
    std::size_t pending_event_bytes{0};
    // Lifetime counters/high-water marks for bounded-queue operational diagnostics.
    std::uint64_t command_admission_rejections{0};
    std::uint64_t command_execution_rejections{0};
    std::size_t event_queue_high_watermark{0};
    std::size_t event_bytes_high_watermark{0};
    std::size_t desired_peers{0};
    std::size_t active_desired_peers{0};
    // Cumulative retry dial attempts and successful re-authentications;
    // scheduled/exhausted values are current peer gauges.
    std::uint64_t reconnect_attempts{0};
    std::uint64_t successful_reauthentications{0};
    std::uint64_t heartbeat_timeouts{0};
    std::size_t scheduled_retries{0};
    std::size_t peers_with_exhausted_retries{0};
    std::chrono::milliseconds uptime{0};
    std::string failure_message;
};

// Owns the control-plane manager on one dedicated I/O thread. The manager, registry,
// SSL_CTX objects and identity map must outlive the service. Producers submit bounded
// commands; consumers drain bounded immutable events. No manager method is called by
// producer/consumer threads.
class ControlPlaneService : public IAuthenticatedServerTransport {
public:
    ControlPlaneService(std::unique_ptr<OpenSslMtlsControlPlane> control_plane,
                        ControlPlaneServiceLimits service_limits = {},
                        OpenSslMtlsControlPlaneLimits plane_limits = {});
    ~ControlPlaneService();

    ControlPlaneService(const ControlPlaneService&) = delete;
    ControlPlaneService& operator=(const ControlPlaneService&) = delete;

    bool start();
    void stop() noexcept;
    bool running() const noexcept;
    // Returns a consistent snapshot without touching manager/worker-owned state.
    ControlPlaneServiceHealth health() const;
    // Returns a stable, sorted snapshot of desired outbound peers; never reads worker-owned maps.
    std::vector<ControlPlanePeerHealth> peer_health() const;
    // Returns only sessions authenticated by the mTLS manager and still active.
    std::optional<AuthenticatedServerPeer> authenticated_peer(
        dwe::core::SessionId session) const override;

    // true means the command was accepted into the bounded queue, not that the
    // network operation succeeded. Immediate dial rejection is CommandRejected;
    // later pre-authentication failure is PeerConnectFailed and an established
    // session loss is PeerDisconnected. Retryable failures are retried by the worker.
    // Commands still queued when the worker observes stop are cancelled; a batch
    // already claimed by the worker may finish before shutdown completes.
    bool connect_peer(std::string host, std::uint16_t port, ServerID expected_server,
                      std::string server_name = {});
    // Heartbeat frames are reserved for the service liveness protocol and are rejected here.
    bool queue(dwe::core::SessionId session, ServerControlFrame frame);
    // Removes a desired peer, closes its current session, and cancels future retries.
    // true means the command was accepted; completion is reported as PeerRemoved,
    // while an unknown peer is reported as CommandRejected.
    bool remove_peer(ServerID server);
    // Gracefully retires an authenticated desired outbound peer. The session is closed
    // with bounded TLS close_notify and the desired peer reconnect policy will redial it.
    // Completion is reported as PeerRetired; initiation as PeerRetirementStarted.
    bool retire_peer(ServerID server);
    // Queues a TLS context swap on the I/O owner thread. The service retains
    // references immediately, so callers may release their refs after this returns.
    // true means accepted; completion is TlsContextsRotated or CommandRejected.
    // Client-context rotation schedules exact authenticated desired outbound sessions;
    // server-context rotation schedules exact authenticated inbound sessions. Both use
    // graceful retirement after tls_rotation_grace_period. Remote peers reconnect outbound.
    bool rotate_tls_contexts(SSL_CTX* server_context, SSL_CTX* client_context);

    // Drains up to max_events in FIFO order. Returns immediately.
    std::vector<ControlPlaneServiceEvent> drain_events(std::size_t max_events);

private:
    struct ConnectCommand {
        std::string host;
        std::uint16_t port{0};
        ServerID expected_server{};
        std::string server_name;
    };
    struct QueueCommand {
        dwe::core::SessionId session{0};
        ServerControlFrame frame;
    };
    struct DesiredPeer {
        std::string host;
        std::uint16_t port{0};
        std::string server_name;
    };
    struct PeerDiagnostics {
        std::uint64_t disconnect_count{0};
        std::uint64_t connect_failure_count{0};
        std::uint64_t heartbeat_timeout_count{0};
        ControlPlanePeerFailureKind last_failure{ControlPlanePeerFailureKind::None};
        ControlPlaneFailureReason last_failure_reason{ControlPlaneFailureReason::None};
        int last_ssl_error{0};
        int last_native_error{0};
        unsigned long last_openssl_error{0};
        long last_certificate_verify_result{X509_V_OK};
        bool last_failure_retryable{false};
        std::chrono::steady_clock::time_point last_failure_at{};
        std::string last_failure_message;
    };
    struct RemovePeerCommand { ServerID server{}; };
    struct RetirePeerCommand { ServerID server{}; };
    struct PendingTlsRetirement {
        dwe::core::SessionId session{0};
        std::chrono::steady_clock::time_point deadline{};
        ServerID server{};
    };
    struct RotateContextsCommand {
        SSL_CTX* server_context{nullptr};
        SSL_CTX* client_context{nullptr};
        RotateContextsCommand(SSL_CTX* server, SSL_CTX* client) noexcept
            : server_context(server), client_context(client) {}
        ~RotateContextsCommand() {
            SSL_CTX_free(server_context);
            SSL_CTX_free(client_context);
        }
        RotateContextsCommand(const RotateContextsCommand&) = delete;
        RotateContextsCommand& operator=(const RotateContextsCommand&) = delete;
        RotateContextsCommand(RotateContextsCommand&& other) noexcept
            : server_context(std::exchange(other.server_context, nullptr)),
              client_context(std::exchange(other.client_context, nullptr)) {}
        RotateContextsCommand& operator=(RotateContextsCommand&& other) noexcept {
            if (this != &other) {
                SSL_CTX_free(server_context);
                SSL_CTX_free(client_context);
                server_context = std::exchange(other.server_context, nullptr);
                client_context = std::exchange(other.client_context, nullptr);
            }
            return *this;
        }
    };
    using Command = std::variant<ConnectCommand, QueueCommand, RemovePeerCommand,
                                 RetirePeerCommand, RotateContextsCommand>;

    void run() noexcept;
    bool push_command(Command command);
    static std::size_t command_bytes(const Command& command) noexcept;
    static std::size_t event_bytes(const ControlPlaneServiceEvent& event) noexcept;
    std::size_t manager_event_reserve_bytes() const noexcept;
    std::size_t command_event_reserve_bytes() const noexcept;

    std::unique_ptr<OpenSslMtlsControlPlane> control_plane_;
    ControlPlaneServiceLimits service_limits_;
    OpenSslMtlsControlPlaneLimits plane_limits_;
    // Worker-thread-owned desired outbound endpoints and active sessions for those peers.
    std::unordered_map<std::uint64_t, DesiredPeer> desired_peers_;
    std::size_t desired_peer_bytes_{0};
    std::unordered_map<std::uint64_t, dwe::core::SessionId> desired_sessions_;
    std::unordered_map<std::uint64_t, dwe::core::SessionId> authenticated_sessions_;
    std::unordered_map<std::uint64_t, dwe::core::SessionId> retiring_sessions_;
    // Bounded by desired_peers_; stores exact pre-rotation outbound sessions.
    std::unordered_map<std::uint64_t, PendingTlsRetirement> pending_tls_retirements_;
    // Authenticated inbound sessions are keyed by exact session ID and bounded by max_peers.
    std::unordered_map<dwe::core::SessionId, ServerID> inbound_sessions_;
    std::unordered_map<dwe::core::SessionId, PendingTlsRetirement> pending_inbound_tls_retirements_;
    // Worker-owned diagnostics are bounded by the desired-peer limit.
    std::unordered_map<std::uint64_t, PeerDiagnostics> peer_diagnostics_;
    OutboundPeerReconnectPolicy reconnect_policy_;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Command> commands_;
    std::size_t pending_command_bytes_{0};
    // Counts queued plus worker-owned commands, matching command_capacity semantics.
    std::size_t pending_command_count_{0};
    std::deque<ControlPlaneServiceEvent> events_;
    std::size_t pending_event_bytes_{0};
    std::uint64_t command_admission_rejections_{0};
    std::uint64_t command_execution_rejections_{0};
    std::size_t event_queue_high_watermark_{0};
    std::size_t event_bytes_high_watermark_{0};
    std::size_t published_desired_peers_{0};
    std::size_t published_active_desired_peers_{0};
    std::uint64_t published_reconnect_attempts_{0};
    std::uint64_t published_successful_reauthentications_{0};
    std::uint64_t published_heartbeat_timeouts_{0};
    std::size_t published_scheduled_retries_{0};
    std::size_t published_exhausted_retry_peers_{0};
    std::vector<ControlPlanePeerHealth> published_peer_health_;
    std::unordered_map<dwe::core::SessionId, AuthenticatedServerPeer>
        published_authenticated_peers_;
    std::chrono::steady_clock::time_point started_at_{};
    std::chrono::steady_clock::time_point stopped_at_{};
    std::string worker_failure_message_;
    std::thread worker_;
    bool started_{false};
    bool stopping_{false};
    bool stopped_{false};
    bool worker_exited_{false};
    std::mutex stop_mutex_;
};

} // namespace dwe::world
