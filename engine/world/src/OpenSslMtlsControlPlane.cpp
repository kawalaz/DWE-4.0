#include "dwe/world/OpenSslMtlsControlPlane.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace dwe::world {

OpenSslMtlsControlPlane::OpenSslMtlsControlPlane(
    SSL_CTX* server_context, OpenSslMtlsPeerRegistry& registry,
    const MtlsServerIdentityMap& identities, OpenSslMtlsControlPlaneLimits limits)
    : context_(server_context), registry_(registry), identities_(identities),
      limits_(limits) {
    limits_.channel.frames.max_frames_per_feed = std::min(
        limits_.channel.frames.max_frames_per_feed, limits_.max_events_per_poll);
}

OpenSslMtlsControlPlane::~OpenSslMtlsControlPlane() { close(); }

bool OpenSslMtlsControlPlane::listen(const std::string& address, std::uint16_t port,
                                     int backlog, std::string* error) {
    if (error) error->clear();
    const int verify_mode = context_ ? SSL_CTX_get_verify_mode(context_) : 0;
    if (!context_ || (verify_mode & SSL_VERIFY_PEER) == 0 ||
        (verify_mode & SSL_VERIFY_FAIL_IF_NO_PEER_CERT) == 0 ||
        limits_.max_peers == 0 || limits_.max_accepts_per_poll == 0 ||
        limits_.max_events_per_poll == 0 || limits_.max_event_bytes_per_poll == 0 ||
        limits_.max_global_pending_bytes == 0 ||
        limits_.max_event_bytes_per_poll < limits_.channel.frames.max_frame_bytes ||
        limits_.handshake_timeout.count() <= 0 ||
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

ControlPlanePollResult OpenSslMtlsControlPlane::poll(
    std::vector<ControlPlaneEvent>& events) {
    ControlPlanePollResult result{};
    if (!listener_.is_open() || !context_) return result;

    for (std::size_t accepted = 0;
         accepted < limits_.max_accepts_per_poll && peers_.size() < limits_.max_peers;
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
            std::move(socket), context_, MtlsConnectionRole::Server, limits_.channel);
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
    std::vector<dwe::core::SessionId> remove;
    remove.reserve(peers_.size());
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
        auto& channel = *peer.channel;
        if (!peer.authenticated) {
            if (now - peer.accepted_at >= limits_.handshake_timeout) {
                remove.push_back(session);
                ++result.rejected;
                continue;
            }
            const auto handshake = channel.advance_handshake();
            if (handshake.status == MtlsIoStatus::Error ||
                handshake.status == MtlsIoStatus::Closed) {
                remove.push_back(session);
                ++result.rejected;
                continue;
            }
            if (handshake.status != MtlsIoStatus::Complete) continue;

            if (!channel.bind_authenticated_peer(registry_, session, identities_)) {
                remove.push_back(session);
                ++result.rejected;
                continue;
            }
            const auto identity = registry_.authenticated_peer(session);
            if (!identity) {
                remove.push_back(session);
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
        if (write.status == ControlChannelStatus::Error ||
            write.status == ControlChannelStatus::Closed ||
            write.status == ControlChannelStatus::ProtocolError) {
            remove.push_back(session);
            continue;
        }

        // Leave unread TLS records in the kernel when the caller's bounded event
        // batch is full. This applies backpressure instead of growing an internal queue.
        const auto max_frame = limits_.channel.frames.max_frame_bytes;
        if (limits_.max_events_per_poll - frame_events <
                limits_.channel.frames.max_frames_per_feed ||
            max_frame > limits_.max_event_bytes_per_poll -
                std::min(event_bytes, limits_.max_event_bytes_per_poll)) continue;

        std::vector<ServerControlFrame> frames;
        last_read_session_ = session;
        const auto read = channel.pump_read(frames);
        if (read.status == ControlChannelStatus::Error ||
            read.status == ControlChannelStatus::Closed ||
            read.status == ControlChannelStatus::ProtocolError) {
            remove.push_back(session);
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

    for (const auto session : remove) disconnect_peer(session, events, result);
    return result;
}

bool OpenSslMtlsControlPlane::queue(dwe::core::SessionId session,
                                    const ServerControlFrame& frame) {
    const auto found = peers_.find(session);
    if (found == peers_.end() || !found->second.authenticated) return false;

    const auto current = queued_bytes();
    if (current >= limits_.max_global_pending_bytes) return false;
    const auto encoded = ServerControlFrameCodec::encode(frame, limits_.channel.frames);
    if (!encoded || encoded->size() >
        limits_.max_global_pending_bytes - current) return false;
    return found->second.channel->queue(frame);
}

void OpenSslMtlsControlPlane::close() noexcept {
    listener_.close();
    for (auto& [session, peer] : peers_) {
        (void)session;
        if (peer.channel) peer.channel->close();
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
    dwe::core::SessionId session, std::vector<ControlPlaneEvent>& events,
    ControlPlanePollResult& result) {
    const auto found = peers_.find(session);
    if (found == peers_.end()) return;
    if (found->second.authenticated) {
        events.push_back({ControlPlaneEventKind::PeerDisconnected,
                          session, found->second.server, {}});
        ++result.disconnected;
    }
    if (found->second.channel) found->second.channel->close();
    peers_.erase(found);
}

} // namespace dwe::world
