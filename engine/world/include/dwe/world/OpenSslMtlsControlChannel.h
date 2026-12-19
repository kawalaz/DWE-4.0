#pragma once

#include "dwe/world/OpenSslMtlsConnection.h"
#include "dwe/world/ServerControlFrame.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <vector>

namespace dwe::world {

struct OpenSslMtlsControlChannelLimits {
    ServerControlFrameLimits frames{};
    std::size_t max_pending_frames{128};
    std::size_t max_pending_bytes{4u * 1024u * 1024u};
    std::size_t max_write_chunk_bytes{16u * 1024u};
};

enum class ControlChannelStatus : std::uint8_t {
    Progress,
    Idle,
    WantRead,
    WantWrite,
    Closed,
    ProtocolError,
    Error
};

struct ControlChannelResult {
    ControlChannelStatus status{ControlChannelStatus::Error};
    std::size_t bytes{0};
    std::size_t frames{0};
    int ssl_error{0};
    int native_error{0};
};

// Bounded DWSC framing over an already-connected OpenSSL mTLS stream.
// Call pump methods from the connection's single I/O owner thread. Application
// callbacks and world-state mutations belong on the host's serialized event thread.
class OpenSslMtlsControlChannel {
public:
    OpenSslMtlsControlChannel(dwe::network::TcpSocket&& socket, SSL_CTX* context,
                              MtlsConnectionRole role,
                              OpenSslMtlsControlChannelLimits limits = {},
                              std::string server_name = {});
    ~OpenSslMtlsControlChannel() = default;

    OpenSslMtlsControlChannel(const OpenSslMtlsControlChannel&) = delete;
    OpenSslMtlsControlChannel& operator=(const OpenSslMtlsControlChannel&) = delete;

    bool valid() const noexcept { return connection_.valid(); }
    bool handshake_complete() const noexcept { return connection_.handshake_complete(); }
    SSL* native_ssl() noexcept { return connection_.native_ssl(); }
    MtlsIoResult advance_handshake() { return connection_.advance_handshake(); }
    bool bind_authenticated_peer(OpenSslMtlsPeerRegistry& registry,
                                 dwe::core::SessionId session,
                                 const MtlsServerIdentityMap& identities,
                                 std::string* error = nullptr) {
        return connection_.bind_authenticated_peer(registry, session, identities, error);
    }

    bool queue(const ServerControlFrame& frame);
    // Discards queued application data and starts the TLS close_notify exchange.
    void begin_shutdown() noexcept;
    ControlChannelResult pump_shutdown();
    bool shutting_down() const noexcept { return shutting_down_; }
    ControlChannelResult pump_write();
    ControlChannelResult pump_read(std::vector<ServerControlFrame>& completed,
                                   std::size_t max_frames_this_feed = 0);

    std::size_t queued_frames() const noexcept { return writes_.size(); }
    std::size_t queued_bytes() const noexcept { return queued_bytes_; }
    bool has_partial_inbound_frame() const noexcept {
        return decoder_.has_partial_frame() || !pending_read_bytes_.empty();
    }
    void close() noexcept;

private:
    struct PendingWrite {
        std::vector<std::uint8_t> bytes;
        std::size_t offset{0};
        std::size_t retry_size{0};
    };

    static constexpr std::size_t kReadChunkBytes = 16u * 1024u;

    OpenSslMtlsConnection connection_;
    OpenSslMtlsControlChannelLimits limits_;
    ServerControlFrameDecoder decoder_;
    std::deque<PendingWrite> writes_;
    std::vector<std::uint8_t> pending_read_bytes_;
    std::size_t queued_bytes_{0};
    bool shutting_down_{false};
};

} // namespace dwe::world
