#pragma once

#include "dwe/world/OpenSslMtlsControlChannel.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace dwe::world {

struct OpenSslMtlsControlPlaneLimits {
    OpenSslMtlsControlChannelLimits channel{};
    std::size_t max_peers{256};
    std::size_t max_accepts_per_poll{16};
    // Caps decoded frame events; lifecycle events are additionally bounded by max_peers.
    std::size_t max_events_per_poll{256};
    std::size_t max_event_bytes_per_poll{4u * 1024u * 1024u};
    std::size_t max_global_pending_bytes{64u * 1024u * 1024u};
    std::chrono::milliseconds handshake_timeout{std::chrono::seconds(10)};
    std::chrono::milliseconds connect_timeout{std::chrono::seconds(10)};
    std::chrono::milliseconds shutdown_timeout{std::chrono::seconds(5)};
};

enum class ControlPlaneEventKind : std::uint8_t {
    PeerAuthenticated,
    FrameReceived,
    PeerDisconnected,
    PeerConnectFailed
};

enum class ControlPlaneFailureReason : std::uint8_t {
    None,
    TcpConnect,
    TcpConnectTimeout,
    TlsHandshake,
    TlsHandshakeTimeout,
    HeartbeatTimeout,
    CertificateVerification,
    PeerCertificate,
    PeerIdentity,
    Protocol,
    TransportClosed,
    ResourceLimit,
    Unknown,
    AdministrativeShutdown
};

struct ControlPlaneEvent {
    ControlPlaneEventKind kind{ControlPlaneEventKind::FrameReceived};
    dwe::core::SessionId session{0};
    ServerID server{};
    ServerControlFrame frame{};
    // Meaningful only for PeerConnectFailed; false denotes a permanent/configuration failure.
    bool retryable{false};
    ControlPlaneFailureReason failure_reason{ControlPlaneFailureReason::None};
    int ssl_error{0};
    int native_error{0};
    unsigned long openssl_error{0};
    long certificate_verify_result{X509_V_OK};
    // Bounded, sanitized diagnostic text; never contains certificate/private-key material.
    std::string diagnostic;
};

struct ControlPlanePollResult {
    std::size_t accepted{0};
    std::size_t authenticated{0};
    std::size_t received_frames{0};
    std::size_t disconnected{0};
    std::size_t rejected{0};
};

// Bounded multi-peer mTLS control-plane owner with optional inbound listener and outbound dialing.
// All methods are serialized on one dedicated control-plane I/O thread; never call
// poll/queue/close from the world simulation thread. The manager retains its own references
// to the SSL_CTX objects; the registry and identity map remain caller-owned and must outlive it.
class OpenSslMtlsControlPlane {
public:
    OpenSslMtlsControlPlane(SSL_CTX* server_context,
                            OpenSslMtlsPeerRegistry& registry,
                            const MtlsServerIdentityMap& identities,
                            OpenSslMtlsControlPlaneLimits limits = {});
    OpenSslMtlsControlPlane(SSL_CTX* server_context, SSL_CTX* client_context,
                            OpenSslMtlsPeerRegistry& registry,
                            const MtlsServerIdentityMap& identities,
                            OpenSslMtlsControlPlaneLimits limits = {});
    ~OpenSslMtlsControlPlane();

    OpenSslMtlsControlPlane(const OpenSslMtlsControlPlane&) = delete;
    OpenSslMtlsControlPlane& operator=(const OpenSslMtlsControlPlane&) = delete;

    bool listen(const std::string& address, std::uint16_t port, int backlog = 128,
                std::string* error = nullptr);
    ControlPlanePollResult poll(std::vector<ControlPlaneEvent>& events);
    // Starts a non-blocking outbound TCP dial. DNS resolution is synchronous; call only
    // from the dedicated control-plane I/O owner thread, never the world simulation thread.
    bool connect_peer(const std::string& host, std::uint16_t port, ServerID expected_server,
                      std::string server_name, dwe::core::SessionId* session = nullptr,
                      std::string* error = nullptr, bool* retryable = nullptr);
    bool queue(dwe::core::SessionId session, const ServerControlFrame& frame);
    // Immediate administrative close; does not perform TLS close_notify.
    bool close_peer(dwe::core::SessionId session);
    // Begins bounded non-blocking TLS close_notify. Queued application frames are discarded;
    // completion or timeout is reported as PeerDisconnected with AdministrativeShutdown.
    // Call poll() until the resulting event is emitted. Only authenticated peers can retire.
    bool retire_peer(dwe::core::SessionId session);
    // Atomically changes supplied contexts used by future TLS handshakes; nullptr keeps
    // that direction's current context. Existing SSL sessions retain their original context.
    // Call only on the control-plane owner thread. The manager retains its own refs.
    bool rotate_contexts(SSL_CTX* server_context, SSL_CTX* client_context,
                         std::string* error = nullptr);
    void close() noexcept;

    bool listening() const noexcept { return listener_.is_open(); }
    std::uint16_t listening_port() const noexcept { return listener_.local_port(); }
    std::size_t peer_count() const noexcept { return peers_.size(); }
    std::size_t authenticated_peer_count() const noexcept;
    std::size_t queued_bytes() const noexcept;

private:
    static constexpr std::size_t kMaxReadBytesPerPump = 16u * 1024u;

    struct Peer {
        std::unique_ptr<OpenSslMtlsControlChannel> channel;
        dwe::network::TcpSocket pending_socket;
        std::chrono::steady_clock::time_point accepted_at;
        bool outbound{false};
        bool connecting{false};
        std::string server_name;
        ServerID expected_server{};
        bool authenticated{false};
        bool retiring{false};
        std::chrono::steady_clock::time_point shutdown_deadline{};
        ServerID server{};
    };

    dwe::core::SessionId allocate_session() noexcept;
    struct PendingRemoval {
        dwe::core::SessionId session{0};
        bool retryable{false};
        ControlPlaneFailureReason reason{ControlPlaneFailureReason::Unknown};
        int ssl_error{0};
        int native_error{0};
        unsigned long openssl_error{0};
        long certificate_verify_result{X509_V_OK};
        std::string diagnostic;
    };
    void disconnect_peer(const PendingRemoval& removal,
                         std::vector<ControlPlaneEvent>& events,
                         ControlPlanePollResult& result);

    SSL_CTX* server_context_{nullptr};
    SSL_CTX* client_context_{nullptr};
    OpenSslMtlsPeerRegistry& registry_;
    const MtlsServerIdentityMap& identities_;
    OpenSslMtlsControlPlaneLimits limits_;
    dwe::network::TcpSocket listener_;
    std::unordered_map<dwe::core::SessionId, Peer> peers_;
    dwe::core::SessionId next_session_{1};
    dwe::core::SessionId last_read_session_{0};
};

} // namespace dwe::world
