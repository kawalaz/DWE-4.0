#pragma once

#include "dwe/world/OpenSslMtlsControlPlane.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace dwe::world {

// Application-level liveness for authenticated control-plane sessions.
// Heartbeat payload: byte 0 is 0 (ping) or 1 (pong), followed by an 8-byte
// big-endian sequence number. Only one ping may be outstanding per peer.
struct ControlPlaneHeartbeatLimits {
    std::chrono::milliseconds interval{std::chrono::seconds(5)};
    std::chrono::milliseconds timeout{std::chrono::seconds(15)};
    std::size_t max_peers{256};
};

enum class ControlPlaneHeartbeatFrameResult : std::uint8_t {
    NotHeartbeat,
    PongRequired,
    PongAccepted,
    Invalid,
    TimedOut
};

struct ControlPlaneHeartbeatAction {
    dwe::core::SessionId session{0};
    ServerID server{};
    bool timed_out{false};
    ServerControlFrame frame{};
};

class ControlPlaneHeartbeatMonitor {
public:
    using Clock = std::chrono::steady_clock;

    explicit ControlPlaneHeartbeatMonitor(ControlPlaneHeartbeatLimits limits = {})
        : limits_(limits) {}

    bool valid() const noexcept {
        const auto timeout_seconds =
            std::chrono::duration<long double>(limits_.timeout).count();
        const auto max_clock_seconds =
            std::chrono::duration<long double>(Clock::duration::max()).count();
        return limits_.interval.count() > 0 &&
               limits_.timeout > limits_.interval &&
               timeout_seconds <= max_clock_seconds &&
               limits_.max_peers > 0;
    }

    bool authenticated(dwe::core::SessionId session, ServerID server,
                       Clock::time_point now = Clock::now()) {
        if (!valid() || session == 0 || !server) return false;
        const auto existing = peers_.find(session);
        if (existing != peers_.end())
            return existing->second.server == server && !existing->second.timeout_reported;
        if (peers_.size() >= limits_.max_peers) return false;
        peers_.emplace(session, Peer{server, now, {}, 0, 1});
        return true;
    }

    void disconnected(dwe::core::SessionId session) noexcept {
        peers_.erase(session);
    }

    void clear() noexcept { peers_.clear(); }

    ControlPlaneHeartbeatFrameResult on_frame(
        dwe::core::SessionId session, const ServerControlFrame& frame,
        ServerControlFrame* response = nullptr,
        Clock::time_point now = Clock::now()) {
        if (frame.kind != ServerControlFrameKind::Heartbeat)
            return ControlPlaneHeartbeatFrameResult::NotHeartbeat;
        const auto found = peers_.find(session);
        if (found == peers_.end() || found->second.timeout_reported ||
            frame.payload.size() != 9)
            return ControlPlaneHeartbeatFrameResult::Invalid;

        const auto sequence = read_sequence(frame.payload);
        if (sequence == 0) return ControlPlaneHeartbeatFrameResult::Invalid;
        auto& peer = found->second;
        if (frame.payload[0] == 0) {
            if (!response || sequence <= peer.last_remote_sequence)
                return ControlPlaneHeartbeatFrameResult::Invalid;
            peer.last_remote_sequence = sequence;
            *response = make_frame(1, sequence);
            peer.last_activity = now;
            return ControlPlaneHeartbeatFrameResult::PongRequired;
        }
        if (frame.payload[0] != 1 || peer.outstanding == 0 ||
            sequence != peer.outstanding)
            return ControlPlaneHeartbeatFrameResult::Invalid;
        if (now >= peer.ping_sent && now - peer.ping_sent >= limits_.timeout) {
            peer.timeout_reported = true;
            return ControlPlaneHeartbeatFrameResult::TimedOut;
        }

        peer.outstanding = 0;
        peer.last_activity = now;
        return ControlPlaneHeartbeatFrameResult::PongAccepted;
    }

    std::vector<ControlPlaneHeartbeatAction> poll(
        Clock::time_point now = Clock::now()) {
        std::vector<ControlPlaneHeartbeatAction> actions;
        actions.reserve(peers_.size());
        for (auto& [session, peer] : peers_) {
            if (peer.timeout_reported) continue;
            if (peer.outstanding != 0) {
                if (now >= peer.ping_sent && now - peer.ping_sent >= limits_.timeout) {
                    peer.timeout_reported = true;
                    actions.push_back({session, peer.server, true, {}});
                }
                continue;
            }
            if (now < peer.last_activity ||
                now - peer.last_activity < limits_.interval)
                continue;
            auto sequence = peer.next_sequence++;
            if (sequence == 0) sequence = peer.next_sequence++;
            if (peer.next_sequence == 0) peer.next_sequence = 1;
            peer.outstanding = sequence;
            peer.ping_sent = now;
            actions.push_back({session, peer.server, false, make_frame(0, sequence)});
        }
        return actions;
    }

    std::size_t peer_count() const noexcept { return peers_.size(); }

private:
    struct Peer {
        ServerID server{};
        Clock::time_point last_activity;
        Clock::time_point ping_sent;
        std::uint64_t outstanding{0};
        std::uint64_t next_sequence{1};
        std::uint64_t last_remote_sequence{0};
        bool timeout_reported{false};
    };

    static std::uint64_t read_sequence(const std::vector<std::uint8_t>& payload) {
        std::uint64_t value = 0;
        for (std::size_t i = 1; i < payload.size(); ++i)
            value = (value << 8) | payload[i];
        return value;
    }

    static ServerControlFrame make_frame(std::uint8_t type, std::uint64_t sequence) {
        ServerControlFrame frame;
        frame.kind = ServerControlFrameKind::Heartbeat;
        frame.payload.resize(9);
        frame.payload[0] = type;
        for (std::size_t i = 0; i < 8; ++i)
            frame.payload[i + 1] = static_cast<std::uint8_t>(
                sequence >> ((7 - i) * 8));
        return frame;
    }

    ControlPlaneHeartbeatLimits limits_;
    std::unordered_map<dwe::core::SessionId, Peer> peers_;
};

} // namespace dwe::world
