#pragma once

#include "dwe/world/AuthenticatedServerTransport.h"
#include "dwe/world/RegionHandoffWire.h"
#include "dwe/world/ServerControlFrame.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <utility>

namespace dwe::world {

// Bridges DWHT handoff messages to a reliable ordered control-plane frame queue.
// The host calls bind_session after PeerAuthenticated, receive for FrameReceived,
// and unbind_session on disconnect/retirement. All methods are host-thread serialized.
class RegionHandoffControlPlaneAdapter {
public:
    using QueueFn = std::function<bool(dwe::core::SessionId, ServerControlFrame)>;

    RegionHandoffControlPlaneAdapter(ServerID local_server,
                                     const IAuthenticatedServerTransport& identity_source,
                                     QueueFn queue,
                                     std::size_t max_peers = 256)
        : local_server_(local_server), identity_source_(identity_source),
          queue_(std::move(queue)), peers_(local_server, max_peers) {}

    bool bind_session(dwe::core::SessionId session) {
        const auto identity = identity_source_.authenticated_peer(session);
        if (!identity || identity->session != session || !identity->server ||
            identity->server == local_server_) {
            peers_.unbind(session);
            return false;
        }
        const auto existing = peers_.peer_for(session);
        if (existing) {
            if (*existing == identity->server) return true;
            peers_.unbind(session);
            return false;
        }
        return peers_.bind_from_transport(session, identity_source_);
    }

    bool unbind_session(dwe::core::SessionId session) {
        return peers_.unbind(session);
    }

    // true means the bounded ControlPlaneService command queue accepted the frame,
    // not that the remote host received or applied the handoff message.
    bool send(dwe::core::SessionId session, const RegionHandoffWireMessage& message,
              const RegionHandoffWireLimits& limits = {}) {
        if (!queue_ || !bind_session(session)) return false;
        const auto peer = peers_.peer_for(session);
        if (!peer || message.sender != local_server_ || message.target != *peer)
            return false;
        auto encoded = RegionHandoffWireCodec::encode(message, limits);
        if (!encoded) return false;
        ServerControlFrame frame;
        frame.kind = ServerControlFrameKind::Handoff;
        frame.payload = std::move(*encoded);
        return queue_(session, std::move(frame));
    }

    // Call only for a FrameReceived event. Identity is rechecked against the live
    // mTLS service snapshot before trusting any sender/target fields in DWHT.
    bool receive(dwe::core::SessionId session, const ServerControlFrame& frame,
                 RegionHandoffWireMessage& message,
                 const RegionHandoffWireLimits& limits = {}) {
        if (frame.kind != ServerControlFrameKind::Handoff || !bind_session(session))
            return false;
        RegionHandoffWireMessage decoded;
        if (!RegionHandoffWireCodec::decode(frame.payload, decoded, limits) ||
            !peers_.validate_inbound(session, decoded)) return false;
        message = std::move(decoded);
        return true;
    }

    std::optional<ServerID> peer_for(dwe::core::SessionId session) const {
        const auto identity = identity_source_.authenticated_peer(session);
        const auto bound = peers_.peer_for(session);
        if (!identity || identity->session != session || !bound ||
            *bound != identity->server) return std::nullopt;
        return bound;
    }

    std::size_t peer_count() const noexcept { return peers_.size(); }
    ServerID local_server() const noexcept { return local_server_; }

private:
    ServerID local_server_{};
    const IAuthenticatedServerTransport& identity_source_;
    QueueFn queue_;
    RegionHandoffPeerDirectory peers_;
};

} // namespace dwe::world
