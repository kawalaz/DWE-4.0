#pragma once

#include "dwe/network/Authenticator.h"
#include "dwe/world/AuthenticatedServerTransport.h"
#include "dwe/world/ServerControlFrame.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace dwe::world {

enum class PlayerReconnectControlKind : std::uint8_t {
    Request = 1,
    Accepted = 2,
    Rejected = 3,
    Retry = 4
};

struct PlayerReconnectControlMessage {
    PlayerReconnectControlKind kind{PlayerReconnectControlKind::Request};
    std::uint64_t request_id{0};
    dwe::network::PlayerId player{0};
    RegionID region{};
    ServerID requester{};
    ServerID target{};
    std::uint64_t ownership_epoch{0};
    std::uint8_t reason{0};
};

struct PlayerReconnectControlLimits {
    std::size_t max_frame_bytes{256};
};

namespace player_reconnect_control_detail {
inline constexpr std::uint32_t kMagic = 0x44575243; // DWRC
inline constexpr std::uint8_t kVersion = 1;
inline constexpr std::size_t kFrameBytes = 60;

inline void put_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(value >> shift));
}
inline bool get_u64(std::span<const std::uint8_t> in, std::size_t& offset,
                    std::uint64_t& value) {
    if (offset > in.size() || in.size() - offset < 8) return false;
    value = 0;
    for (int i = 0; i < 8; ++i) value = (value << 8) | in[offset++];
    return true;
}
inline void put_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 24));
    out.push_back(static_cast<std::uint8_t>(value >> 16));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value));
}
inline bool get_u32(std::span<const std::uint8_t> in, std::size_t& offset,
                    std::uint32_t& value) {
    if (offset > in.size() || in.size() - offset < 4) return false;
    value = (std::uint32_t(in[offset]) << 24) |
            (std::uint32_t(in[offset + 1]) << 16) |
            (std::uint32_t(in[offset + 2]) << 8) |
            std::uint32_t(in[offset + 3]);
    offset += 4;
    return true;
}
inline bool valid_kind(std::uint8_t value) {
    return value >= static_cast<std::uint8_t>(PlayerReconnectControlKind::Request) &&
           value <= static_cast<std::uint8_t>(PlayerReconnectControlKind::Retry);
}
} // namespace player_reconnect_control_detail

// Wire codec only. Authentication is supplied by the mTLS control-plane session;
// the adapter below binds the claimed requester/target to that live identity.
class PlayerReconnectControlCodec {
public:
    static std::optional<std::vector<std::uint8_t>> encode(
        const PlayerReconnectControlMessage& message,
        const PlayerReconnectControlLimits& limits = {}) {
        using namespace player_reconnect_control_detail;
        const auto kind = static_cast<std::uint8_t>(message.kind);
        if (!valid_kind(kind) || !message.request_id || !message.player ||
            !message.region || !message.requester || !message.target ||
            message.requester == message.target || !message.ownership_epoch ||
            message.reason > 7 ||
            (message.kind == PlayerReconnectControlKind::Request && message.reason != 0) ||
            (message.kind == PlayerReconnectControlKind::Accepted && message.reason != 0) ||
            limits.max_frame_bytes < kFrameBytes ||
            limits.max_frame_bytes > dwe::core::kMaxChannelDataSize ||
            kFrameBytes > limits.max_frame_bytes) return std::nullopt;

        std::vector<std::uint8_t> out;
        out.reserve(kFrameBytes);
        put_u32(out, kMagic);
        out.push_back(kVersion);
        out.push_back(kind);
        out.push_back(0);
        out.push_back(0);
        put_u64(out, message.request_id);
        put_u64(out, message.player);
        put_u64(out, message.region.value);
        put_u64(out, message.requester.value);
        put_u64(out, message.target.value);
        put_u64(out, message.ownership_epoch);
        out.push_back(message.reason);
        out.push_back(0);
        out.push_back(0);
        out.push_back(0);
        return out;
    }

    static bool decode(std::span<const std::uint8_t> bytes,
                       PlayerReconnectControlMessage& output,
                       const PlayerReconnectControlLimits& limits = {}) {
        using namespace player_reconnect_control_detail;
        if (limits.max_frame_bytes < kFrameBytes ||
            limits.max_frame_bytes > dwe::core::kMaxChannelDataSize ||
            bytes.size() != kFrameBytes || bytes.size() > limits.max_frame_bytes)
            return false;

        std::size_t offset = 0;
        std::uint32_t magic{};
        if (!get_u32(bytes, offset, magic) || magic != kMagic ||
            offset + 4 > bytes.size()) return false;
        const auto version = bytes[offset++];
        const auto raw_kind = bytes[offset++];
        const auto flags_a = bytes[offset++];
        const auto flags_b = bytes[offset++];
        std::uint64_t request{}, player{}, region{}, requester{}, target{}, epoch{};
        if (version != kVersion || !valid_kind(raw_kind) || flags_a || flags_b ||
            !get_u64(bytes, offset, request) || !get_u64(bytes, offset, player) ||
            !get_u64(bytes, offset, region) || !get_u64(bytes, offset, requester) ||
            !get_u64(bytes, offset, target) || !get_u64(bytes, offset, epoch) ||
            offset + 4 != bytes.size()) return false;
        const auto reason = bytes[offset++];
        if (bytes[offset++] || bytes[offset++] || bytes[offset++] ||
            !request || !player || !region || !requester || !target ||
            requester == target || !epoch || reason > 7) return false;

        const auto kind = static_cast<PlayerReconnectControlKind>(raw_kind);
        if ((kind == PlayerReconnectControlKind::Request && reason != 0) ||
            (kind == PlayerReconnectControlKind::Accepted && reason != 0)) return false;

        PlayerReconnectControlMessage decoded;
        decoded.kind = kind;
        decoded.request_id = request;
        decoded.player = player;
        decoded.region = {region};
        decoded.requester = {requester};
        decoded.target = {target};
        decoded.ownership_epoch = epoch;
        decoded.reason = reason;
        output = decoded;
        return true;
    }
};

// Binds reconnect control messages to the currently authenticated mTLS peer.
// The host still owns request deduplication, assignment/lease revalidation and the
// decision to accept, reject or retry a remote reconnect.
class PlayerReconnectControlPlaneAdapter {
public:
    using QueueFn = std::function<bool(dwe::core::SessionId, ServerControlFrame)>;

    PlayerReconnectControlPlaneAdapter(ServerID local_server,
                                       const IAuthenticatedServerTransport& identity_source,
                                       QueueFn queue)
        : local_server_(local_server), identity_source_(identity_source),
          queue_(std::move(queue)) {}

    bool send(dwe::core::SessionId session,
              const PlayerReconnectControlMessage& message,
              const PlayerReconnectControlLimits& limits = {}) const {
        const auto peer = live_peer(session);
        if (!queue_ || !peer) return false;
        const bool direction_matches =
            message.kind == PlayerReconnectControlKind::Request
                ? (message.requester == local_server_ && message.target == peer->server)
                : (message.requester == peer->server && message.target == local_server_);
        if (!direction_matches) return false;
        auto payload = PlayerReconnectControlCodec::encode(message, limits);
        if (!payload) return false;
        return queue_(session, ServerControlFrame{
            ServerControlFrameKind::Reconnect, std::move(*payload)});
    }

    bool receive(dwe::core::SessionId session, const ServerControlFrame& frame,
                 PlayerReconnectControlMessage& output,
                 const PlayerReconnectControlLimits& limits = {}) const {
        const auto peer = live_peer(session);
        if (!peer || frame.kind != ServerControlFrameKind::Reconnect) return false;
        PlayerReconnectControlMessage decoded;
        if (!PlayerReconnectControlCodec::decode(frame.payload, decoded, limits))
            return false;
        const bool direction_matches =
            decoded.kind == PlayerReconnectControlKind::Request
                ? (decoded.requester == peer->server && decoded.target == local_server_)
                : (decoded.requester == local_server_ && decoded.target == peer->server);
        if (!direction_matches) return false;
        output = decoded;
        return true;
    }

private:
    std::optional<AuthenticatedServerPeer> live_peer(
        dwe::core::SessionId session) const {
        if (!local_server_ || !session) return std::nullopt;
        const auto peer = identity_source_.authenticated_peer(session);
        if (!peer || peer->session != session || !peer->server ||
            peer->server == local_server_) return std::nullopt;
        return peer;
    }

    ServerID local_server_{};
    const IAuthenticatedServerTransport& identity_source_;
    QueueFn queue_;
};

} // namespace dwe::world
