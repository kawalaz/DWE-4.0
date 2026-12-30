#include "dwe/world/OpenSslMtlsControlPlane.h"

#include <algorithm>
#include <limits>
#include <openssl/err.h>
#include <openssl/x509_vfy.h>
#include <utility>

namespace dwe::world {
namespace {
constexpr auto kMaxShutdownTimeout = std::chrono::minutes(1);
}


OpenSslMtlsControlPlane::OpenSslMtlsControlPlane(
    SSL_CTX* server_context, OpenSslMtlsPeerRegistry& registry,
    const MtlsServerIdentityMap& identities, OpenSslMtlsControlPlaneLimits limits)
    : OpenSslMtlsControlPlane(server_context, nullptr, registry, identities, limits) {}

OpenSslMtlsControlPlane::OpenSslMtlsControlPlane(
    SSL_CTX* server_context, SSL_CTX* client_context,
    OpenSslMtlsPeerRegistry& registry, const MtlsServerIdentityMap& identities,
    OpenSslMtlsControlPlaneLimits limits)
    : server_context_(server_context), client_context_(client_context),
      registry_(registry), identities_(identities), limits_(limits) {
    if (server_context_ && SSL_CTX_up_ref(server_context_) != 1)
        server_context_ = nullptr;
    if (client_context_ && SSL_CTX_up_ref(client_context_) != 1)
        client_context_ = nullptr;
    limits_.channel.frames.max_frames_per_feed = std::min(
        limits_.channel.frames.max_frames_per_feed, limits_.max_events_per_poll);
}

OpenSslMtlsControlPlane::~OpenSslMtlsControlPlane() {
    close();
    SSL_CTX_free(server_context_);
    SSL_CTX_free(client_context_);
}

bool OpenSslMtlsControlPlane::rotate_contexts(
    SSL_CTX* server_context, SSL_CTX* client_context, std::string* error) {
    if (error) error->clear();
    if (!server_context && !client_context) {
        if (error) *error = "at least one replacement mTLS context must be provided";
        return false;
    }
    SSL_CTX* next_server = server_context ? server_context : server_context_;
    SSL_CTX* next_client = client_context ? client_context : client_context_;
    if (!next_server && !next_client) {
        if (error) *error = "replacement would leave the control plane without a TLS context";
        return false;
    }
    if (next_server) {
        const int mode = SSL_CTX_get_verify_mode(next_server);
        if ((mode & SSL_VERIFY_PEER) == 0 ||
            (mode & SSL_VERIFY_FAIL_IF_NO_PEER_CERT) == 0) {
            if (error) *error = "replacement server context must require peer certificates";
            return false;
        }
    }
    if (next_client) {
        const int mode = SSL_CTX_get_verify_mode(next_client);
        if ((mode & SSL_VERIFY_PEER) == 0 ||
            SSL_CTX_get0_certificate(next_client) == nullptr ||
            SSL_CTX_get0_privatekey(next_client) == nullptr ||
            SSL_CTX_check_private_key(next_client) != 1) {
            if (error) *error = "replacement client context must verify peers and contain a matching local identity";
            return false;
        }
    }

    if (server_context && SSL_CTX_up_ref(server_context) != 1) {
        if (error) *error = "could not retain replacement server context";
        return false;
    }
    if (client_context && SSL_CTX_up_ref(client_context) != 1) {
        SSL_CTX_free(server_context);
        if (error) *error = "could not retain replacement client context";
        return false;
    }

    // This method is serialized on the I/O owner thread. SSL_new() retains its own
    // reference, so releasing the manager's old refs cannot invalidate active sessions.
    if (server_context) {
        SSL_CTX* previous = server_context_;
        server_context_ = server_context;
        SSL_CTX_free(previous);
    }
    if (client_context) {
        SSL_CTX* previous = client_context_;
        client_context_ = client_context;
        SSL_CTX_free(previous);
    }
    return true;
}

bool OpenSslMtlsControlPlane::listen(const std::string& address, std::uint16_t port,
                                     int backlog, std::string* error) {
    if (error) error->clear();
    const int verify_mode = server_context_ ? SSL_CTX_get_verify_mode(server_context_) : 0;
    if (!server_context_ || (verify_mode & SSL_VERIFY_PEER) == 0 ||
        (verify_mode & SSL_VERIFY_FAIL_IF_NO_PEER_CERT) == 0 ||
        limits_.max_peers == 0 || limits_.max_accepts_per_poll == 0 ||
        limits_.max_events_per_poll == 0 || limits_.max_event_bytes_per_poll == 0 ||
        limits_.max_global_pending_bytes == 0 ||
        limits_.max_event_bytes_per_poll < kMaxReadBytesPerPump ||
        limits_.handshake_timeout.count() <= 0 || limits_.connect_timeout.count() <= 0 ||
        limits_.shutdown_timeout.count() <= 0 ||
        limits_.shutdown_timeout > kMaxShutdownTimeout ||
        limits_.channel.frames.max_frame_bytes < 12 ||
        limits_.channel.frames.max_frames_per_feed == 0 ||
        limits_.channel.max_pending_frames == 0 ||
        limits_.channel.max_pending_bytes == 0 ||
        limits_.channel.max_write_chunk_bytes == 0) {
        if (error) *error = "invalid mTLS control-plane context or resource limits";
        return false;
    }
    if (!peers_.empty()) {
        if (error) *error = "cannot replace listener while peers are active";
        return false;
    }
    return listener_.listen(address, port, backlog, error);
}

bool OpenSslMtlsControlPlane::connect_peer(
    const std::string& host, std::uint16_t port, ServerID expected_server,
    std::string server_name, dwe::core::SessionId* session, std::string* error,
    bool* retryable) {
    if (error) error->clear();
    if (session) *session = 0;
    if (retryable) *retryable = false;
    const int verify_mode = client_context_ ? SSL_CTX_get_verify_mode(client_context_) : 0;
    const bool client_identity_ready = client_context_ &&
        SSL_CTX_get0_certificate(client_context_) != nullptr &&
        SSL_CTX_get0_privatekey(client_context_) != nullptr &&
        SSL_CTX_check_private_key(client_context_) == 1;
    if (!client_context_ || !client_identity_ready ||
        (verify_mode & SSL_VERIFY_PEER) == 0 ||
        host.empty() || port == 0 || !expected_server ||
        limits_.max_peers == 0 ||
        limits_.max_events_per_poll == 0 || limits_.max_event_bytes_per_poll < kMaxReadBytesPerPump ||
        limits_.max_global_pending_bytes == 0 ||
        limits_.handshake_timeout.count() <= 0 || limits_.connect_timeout.count() <= 0 ||
        limits_.shutdown_timeout.count() <= 0 ||
        limits_.shutdown_timeout > kMaxShutdownTimeout ||
        limits_.channel.frames.max_frame_bytes < 12 ||
        limits_.channel.frames.max_frames_per_feed == 0 ||
        limits_.channel.max_pending_frames == 0 ||
        limits_.channel.max_pending_bytes == 0 ||
        limits_.channel.max_write_chunk_bytes == 0) {
        if (error) *error = "invalid outbound mTLS context, target, or resource limits";
        return false;
    }
    if (peers_.size() >= limits_.max_peers) {
        if (retryable) *retryable = true;
        if (error) *error = "outbound peer capacity is temporarily exhausted";
        return false;
    }
    for (const auto& [existing_session, existing] : peers_) {
        (void)existing_session;
        if ((existing.outbound && existing.expected_server == expected_server) ||
            (existing.authenticated && existing.server == expected_server)) {
            if (error) *error = "an outbound or authenticated session already targets this ServerID";
            return false;
        }
    }

    dwe::network::TcpSocket socket;
    int native_error = 0;
    const auto status = socket.connect(host, port, &native_error);
    if (status != dwe::network::TcpSocketStatus::Ok &&
        status != dwe::network::TcpSocketStatus::InProgress) {
        if (retryable) *retryable = true;
        if (error) *error = "outbound TCP connection could not be started (native error " +
                            std::to_string(native_error) + ")";
        return false;
    }

    const auto id = allocate_session();
    if (id == 0) {
        socket.close();
        if (error) *error = "control-plane session capacity exhausted";
        return false;
    }

    Peer peer;
    peer.pending_socket = std::move(socket);
    peer.accepted_at = std::chrono::steady_clock::now();
    peer.outbound = true;
    peer.connecting = status == dwe::network::TcpSocketStatus::InProgress;
    peer.server_name = server_name.empty() ? host : std::move(server_name);
    peer.expected_server = expected_server;
    if (!peer.connecting) {
        peer.channel = std::make_unique<OpenSslMtlsControlChannel>(
            std::move(peer.pending_socket), client_context_, MtlsConnectionRole::Client,
            limits_.channel, peer.server_name);
        if (!peer.channel->valid()) {
            if (error) *error = "could not initialize outbound mTLS channel";
            return false;
        }
    }
    peers_.emplace(id, std::move(peer));
    if (session) *session = id;
    return true;
}

ControlPlanePollResult OpenSslMtlsControlPlane::poll(
    std::vector<ControlPlaneEvent>& events) {
    ControlPlanePollResult result{};
    if (!server_context_ && !client_context_) return result;

    for (std::size_t accepted = 0;
         listener_.is_open() && accepted < limits_.max_accepts_per_poll &&
             peers_.size() < limits_.max_peers;
         ++accepted) {
        dwe::network::TcpSocket socket;
        const auto status = listener_.accept(socket);
        if (status == dwe::network::TcpSocketStatus::WouldBlock) break;
        if (status != dwe::network::TcpSocketStatus::Ok) {
            ++result.rejected;
            continue;
        }

        const auto session = allocate_session();
        if (session == 0) {
            socket.close();
            ++result.rejected;
            break;
        }
        auto channel = std::make_unique<OpenSslMtlsControlChannel>(
            std::move(socket), server_context_, MtlsConnectionRole::Server, limits_.channel);
        if (!channel->valid()) {
            channel->close();
            ++result.rejected;
            continue;
        }
        Peer peer;
        peer.channel = std::move(channel);
        peer.accepted_at = std::chrono::steady_clock::now();
        peers_.emplace(session, std::move(peer));
        ++result.accepted;
    }

    const auto now = std::chrono::steady_clock::now();
    std::vector<PendingRemoval> remove;
    remove.reserve(peers_.size());
    const auto schedule_remove = [&](dwe::core::SessionId id, bool retryable,
                                     ControlPlaneFailureReason reason,
                                     std::string diagnostic = {},
                                     const MtlsIoResult* tls = nullptr,
                                     int native_error = 0) {
        PendingRemoval pending;
        pending.session = id;
        pending.retryable = retryable;
        pending.reason = reason;
        pending.native_error = native_error;
        pending.diagnostic = std::move(diagnostic);
        if (tls) {
            pending.ssl_error = tls->ssl_error;
            pending.native_error = tls->native_error;
            pending.openssl_error = tls->openssl_error;
            pending.certificate_verify_result = tls->certificate_verify_result;
            if (tls->openssl_error != 0 && pending.diagnostic.size() < 200) {
                char detail[128]{};
                ERR_error_string_n(tls->openssl_error, detail, sizeof(detail));
                if (detail[0] != '\0') {
                    if (!pending.diagnostic.empty()) pending.diagnostic += ": ";
                    pending.diagnostic += detail;
                }
            }
        }
        if (pending.diagnostic.size() > 256) pending.diagnostic.resize(256);
        remove.push_back(std::move(pending));
    };
    std::size_t event_bytes = 0;
    std::size_t frame_events = 0;

    std::vector<dwe::core::SessionId> order;
    order.reserve(peers_.size());
    for (const auto& entry : peers_) order.push_back(entry.first);
    std::sort(order.begin(), order.end());
    const auto start = std::upper_bound(order.begin(), order.end(), last_read_session_);
    std::rotate(order.begin(), start, order.end());

    for (const auto session : order) {
        auto found = peers_.find(session);
        if (found == peers_.end()) continue;
        auto& peer = found->second;
        if (peer.retiring) {
            if (now >= peer.shutdown_deadline) {
                schedule_remove(session, false,
                    ControlPlaneFailureReason::AdministrativeShutdown,
                    "TLS close_notify shutdown deadline expired; socket force-closed");
                continue;
            }
            const auto shutdown = peer.channel
                ? peer.channel->pump_shutdown()
                : ControlChannelResult{ControlChannelStatus::Closed};
            if (shutdown.status == ControlChannelStatus::Closed ||
                shutdown.status == ControlChannelStatus::Error ||
                shutdown.status == ControlChannelStatus::ProtocolError) {
                schedule_remove(session, false,
                    ControlPlaneFailureReason::AdministrativeShutdown,
                    shutdown.status == ControlChannelStatus::Closed
                        ? "TLS close_notify exchange completed"
                        : "TLS shutdown failed; socket force-closed");
            }
            continue;
        }
        if (peer.outbound && peer.connecting) {
            if (now - peer.accepted_at >= limits_.connect_timeout) {
                schedule_remove(session, true, ControlPlaneFailureReason::TcpConnectTimeout,
                    "TCP connection deadline expired");
                ++result.rejected;
                continue;
            }
            int connect_native_error = 0;
            const auto connected = peer.pending_socket.finish_connect(&connect_native_error);
            if (connected == dwe::network::TcpSocketStatus::InProgress) continue;
            if (connected != dwe::network::TcpSocketStatus::Ok) {
                schedule_remove(session, true, ControlPlaneFailureReason::TcpConnect,
                    "non-blocking TCP connect failed", nullptr, connect_native_error);
                ++result.rejected;
                continue;
            }
            peer.connecting = false;
            peer.accepted_at = now;
            peer.channel = std::make_unique<OpenSslMtlsControlChannel>(
                std::move(peer.pending_socket), client_context_, MtlsConnectionRole::Client,
                limits_.channel, peer.server_name);
            if (!peer.channel->valid()) {
                schedule_remove(session, false, ControlPlaneFailureReason::TlsHandshake,
                    "could not initialize outbound TLS channel");
                ++result.rejected;
                continue;
            }
        }
        if (!peer.channel) {
            schedule_remove(session, false, ControlPlaneFailureReason::Unknown,
                    "control-plane peer has no TLS channel");
            ++result.rejected;
            continue;
        }
        auto& channel = *peer.channel;
        if (!peer.authenticated) {
            if (now - peer.accepted_at >= limits_.handshake_timeout) {
                schedule_remove(session, true, ControlPlaneFailureReason::TlsHandshakeTimeout,
                    "TLS handshake deadline expired");
                ++result.rejected;
                continue;
            }
            const auto handshake = channel.advance_handshake();
            if (handshake.status == MtlsIoStatus::Error ||
                handshake.status == MtlsIoStatus::Closed) {
                const bool verification_failed =
                    handshake.certificate_verify_result != X509_V_OK;
                schedule_remove(session, false,
                    verification_failed ? ControlPlaneFailureReason::CertificateVerification
                                        : ControlPlaneFailureReason::TlsHandshake,
                    verification_failed ? X509_verify_cert_error_string(
                        static_cast<long>(handshake.certificate_verify_result))
                                        : "TLS handshake failed",
                    &handshake);
                ++result.rejected;
                continue;
            }
            if (handshake.status != MtlsIoStatus::Complete) continue;

            std::string identity_error;
            if (!channel.bind_authenticated_peer(registry_, session, identities_, &identity_error)) {
                const auto* tls = channel.native_ssl();
                const long verify_result = tls ? SSL_get_verify_result(tls) : X509_V_OK;
                const bool identity_mapping_error =
                    identity_error.find("URI SAN") != std::string::npos ||
                    identity_error.find("mapped") != std::string::npos;
                const auto reason = verify_result != X509_V_OK
                    ? ControlPlaneFailureReason::CertificateVerification
                    : (identity_mapping_error
                        ? ControlPlaneFailureReason::PeerIdentity
                        : (identity_error.find("certificate") != std::string::npos
                            ? ControlPlaneFailureReason::PeerCertificate
                            : ControlPlaneFailureReason::PeerIdentity));
                schedule_remove(session, false, reason,
                    identity_error.empty() ? "peer identity validation failed" : identity_error);
                ++result.rejected;
                continue;
            }
            const auto identity = registry_.authenticated_peer(session);
            if (!identity) {
                schedule_remove(session, false, ControlPlaneFailureReason::PeerIdentity,
                    "authenticated identity lookup failed");
                ++result.rejected;
                continue;
            }
            if (peer.outbound && identity->server != peer.expected_server) {
                channel.close();
                schedule_remove(session, false, ControlPlaneFailureReason::PeerIdentity,
                    "authenticated peer identity does not match expected ServerID");
                ++result.rejected;
                continue;
            }
            peer.authenticated = true;
            peer.server = identity->server;
            events.push_back({ControlPlaneEventKind::PeerAuthenticated,
                              session, peer.server, {}});
            ++result.authenticated;
        }

        if (!peer.authenticated) continue;

        const auto write = channel.pump_write();
        if (write.status == ControlChannelStatus::Closed) {
            peer.retiring = true;
            peer.shutdown_deadline = now + limits_.shutdown_timeout;
            channel.begin_shutdown();
            continue;
        }
        if (write.status == ControlChannelStatus::Error ||
            write.status == ControlChannelStatus::ProtocolError) {
            schedule_remove(session, false,
                    write.status == ControlChannelStatus::ProtocolError
                        ? ControlPlaneFailureReason::Protocol
                        : ControlPlaneFailureReason::TransportClosed,
                    "TLS control-channel write failed");
            continue;
        }

        // Leave unread TLS records in the kernel when the caller's bounded event
        // batch is full. This applies backpressure instead of growing an internal queue.
        if (frame_events >= limits_.max_events_per_poll ||
            kMaxReadBytesPerPump > limits_.max_event_bytes_per_poll -
                std::min(event_bytes, limits_.max_event_bytes_per_poll)) continue;

        std::vector<ServerControlFrame> frames;
        last_read_session_ = session;
        const auto read = channel.pump_read(
            frames, limits_.max_events_per_poll - frame_events);
        if (read.status == ControlChannelStatus::Closed) {
            // A clean peer close_notify is a request to finish the reciprocal TLS
            // shutdown, not an abrupt transport loss. Stop application traffic and
            // drive our close_notify on subsequent bounded poll iterations.
            peer.retiring = true;
            peer.shutdown_deadline = now + limits_.shutdown_timeout;
            channel.begin_shutdown();
            continue;
        }
        if (read.status == ControlChannelStatus::Error ||
            read.status == ControlChannelStatus::ProtocolError) {
            schedule_remove(session, false,
                    read.status == ControlChannelStatus::ProtocolError
                        ? ControlPlaneFailureReason::Protocol
                        : ControlPlaneFailureReason::TransportClosed,
                    "TLS control-channel read failed");
            continue;
        }
        for (auto& frame : frames) {
            event_bytes += frame.payload.size();
            events.push_back({ControlPlaneEventKind::FrameReceived, session,
                              peer.server, std::move(frame)});
            ++frame_events;
            ++result.received_frames;
        }
    }

    for (const auto& removal : remove)
        disconnect_peer(removal, events, result);
    return result;
}

bool OpenSslMtlsControlPlane::queue(dwe::core::SessionId session,
                                    const ServerControlFrame& frame) {
    const auto found = peers_.find(session);
    if (found == peers_.end() || !found->second.authenticated || found->second.retiring) return false;

    const auto current = queued_bytes();
    if (current >= limits_.max_global_pending_bytes) return false;
    const auto encoded = ServerControlFrameCodec::encode(frame, limits_.channel.frames);
    if (!encoded || encoded->size() >
        limits_.max_global_pending_bytes - current) return false;
    return found->second.channel->queue(frame);
}

bool OpenSslMtlsControlPlane::retire_peer(dwe::core::SessionId session) {
    const auto found = peers_.find(session);
    if (found == peers_.end() || !found->second.authenticated ||
        !found->second.channel || found->second.retiring ||
        limits_.shutdown_timeout.count() <= 0)
        return false;
    auto& peer = found->second;
    peer.retiring = true;
    peer.shutdown_deadline = std::chrono::steady_clock::now() + limits_.shutdown_timeout;
    peer.channel->begin_shutdown();
    return true;
}

bool OpenSslMtlsControlPlane::close_peer(dwe::core::SessionId session) {
    const auto found = peers_.find(session);
    if (found == peers_.end()) return false;
    if (found->second.channel) found->second.channel->close();
    found->second.pending_socket.close();
    peers_.erase(found);
    return true;
}

void OpenSslMtlsControlPlane::close() noexcept {
    listener_.close();
    for (auto& [session, peer] : peers_) {
        (void)session;
        if (peer.channel) peer.channel->close();
        peer.pending_socket.close();
    }
    peers_.clear();
}

std::size_t OpenSslMtlsControlPlane::authenticated_peer_count() const noexcept {
    return static_cast<std::size_t>(std::count_if(
        peers_.begin(), peers_.end(),
        [](const auto& entry) { return entry.second.authenticated; }));
}

std::size_t OpenSslMtlsControlPlane::queued_bytes() const noexcept {
    std::size_t total = 0;
    for (const auto& [session, peer] : peers_) {
        (void)session;
        if (!peer.channel) continue;
        const auto bytes = peer.channel->queued_bytes();
        if (bytes > std::numeric_limits<std::size_t>::max() - total)
            return std::numeric_limits<std::size_t>::max();
        total += bytes;
    }
    return total;
}

dwe::core::SessionId OpenSslMtlsControlPlane::allocate_session() noexcept {
    for (std::size_t attempt = 0; attempt <= peers_.size(); ++attempt) {
        if (next_session_ == 0) return 0;
        const auto candidate = next_session_++;
        if (candidate != 0 && peers_.find(candidate) == peers_.end()) return candidate;
    }
    return 0;
}

void OpenSslMtlsControlPlane::disconnect_peer(
    const PendingRemoval& removal, std::vector<ControlPlaneEvent>& events,
    ControlPlanePollResult& result) {
    const auto found = peers_.find(removal.session);
    if (found == peers_.end()) return;
    if (found->second.authenticated) {
        ControlPlaneEvent disconnected;
        disconnected.kind = ControlPlaneEventKind::PeerDisconnected;
        disconnected.session = removal.session;
        disconnected.server = found->second.server;
        disconnected.failure_reason = removal.reason;
        disconnected.ssl_error = removal.ssl_error;
        disconnected.native_error = removal.native_error;
        disconnected.openssl_error = removal.openssl_error;
        disconnected.certificate_verify_result = removal.certificate_verify_result;
        disconnected.diagnostic = removal.diagnostic;
        events.push_back(std::move(disconnected));
        ++result.disconnected;
    } else if (found->second.outbound) {
        ControlPlaneEvent failed;
        failed.kind = ControlPlaneEventKind::PeerConnectFailed;
        failed.session = removal.session;
        failed.server = found->second.expected_server;
        failed.retryable = removal.retryable;
        failed.failure_reason = removal.reason;
        failed.ssl_error = removal.ssl_error;
        failed.native_error = removal.native_error;
        failed.openssl_error = removal.openssl_error;
        failed.certificate_verify_result = removal.certificate_verify_result;
        failed.diagnostic = removal.diagnostic;
        events.push_back(std::move(failed));
    }
    if (found->second.channel) found->second.channel->close();
    found->second.pending_socket.close();
    peers_.erase(found);
}

} // namespace dwe::world
