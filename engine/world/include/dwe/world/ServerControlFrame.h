#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace dwe::world {

enum class ServerControlFrameKind : std::uint8_t {
    Heartbeat = 1,
    Handoff = 2,
    Status = 3,
    Reconnect = 4
};

struct ServerControlFrame {
    ServerControlFrameKind kind{ServerControlFrameKind::Status};
    std::vector<std::uint8_t> payload;
};

struct ServerControlFrameLimits {
    std::size_t max_frame_bytes{1024u * 1024u};
    std::size_t max_frames_per_feed{64};
};

namespace server_control_frame_detail {
inline constexpr std::uint32_t kMagic = 0x44575343; // DWSC
inline constexpr std::uint8_t kVersion = 1;
inline constexpr std::size_t kHeaderBytes = 12;

inline void put_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 24));
    out.push_back(static_cast<std::uint8_t>(value >> 16));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value));
}
inline std::uint32_t get_u32(std::span<const std::uint8_t> bytes, std::size_t offset) {
    return (std::uint32_t(bytes[offset]) << 24) |
           (std::uint32_t(bytes[offset + 1]) << 16) |
           (std::uint32_t(bytes[offset + 2]) << 8) |
           std::uint32_t(bytes[offset + 3]);
}
inline bool valid_kind(std::uint8_t raw) {
    return raw >= static_cast<std::uint8_t>(ServerControlFrameKind::Heartbeat) &&
           raw <= static_cast<std::uint8_t>(ServerControlFrameKind::Reconnect);
}
} // namespace server_control_frame_detail

class ServerControlFrameCodec {
public:
    static std::optional<std::vector<std::uint8_t>> encode(
        const ServerControlFrame& frame, const ServerControlFrameLimits& limits = {}) {
        using namespace server_control_frame_detail;
        const auto kind = static_cast<std::uint8_t>(frame.kind);
        if (!valid_kind(kind) || limits.max_frame_bytes == 0 ||
            limits.max_frame_bytes < kHeaderBytes ||
            frame.payload.size() > limits.max_frame_bytes - kHeaderBytes ||
            frame.payload.size() > std::numeric_limits<std::uint32_t>::max()) return std::nullopt;

        std::vector<std::uint8_t> out;
        out.reserve(kHeaderBytes + frame.payload.size());
        put_u32(out, kMagic);
        out.push_back(kVersion);
        out.push_back(kind);
        out.push_back(0);
        out.push_back(0);
        put_u32(out, static_cast<std::uint32_t>(frame.payload.size()));
        out.insert(out.end(), frame.payload.begin(), frame.payload.end());
        return out;
    }
};

// Incremental parser for a TLS byte stream. It accepts arbitrary fragmentation and multiple
// coalesced frames while allocating payload storage only after the declared length is bounded.
class ServerControlFrameDecoder {
public:
    explicit ServerControlFrameDecoder(ServerControlFrameLimits limits = {}) : limits_(limits) {}

    bool feed(std::span<const std::uint8_t> input,
              std::vector<ServerControlFrame>& completed,
              std::size_t max_frames_this_feed = 0) {
        const auto frame_limit = max_frames_this_feed == 0
            ? limits_.max_frames_per_feed
            : std::min(limits_.max_frames_per_feed, max_frames_this_feed);
        std::size_t consumed = 0;
        return feed_impl(input, completed, frame_limit, consumed, false);
    }

    // Consume only enough input to complete at most the requested number of frames.
    // The caller retains input.subspan(consumed) and feeds it on a later poll.
    bool feed_some(std::span<const std::uint8_t> input,
                   std::vector<ServerControlFrame>& completed,
                   std::size_t max_frames_this_feed,
                   std::size_t& consumed) {
        const auto frame_limit = std::min(limits_.max_frames_per_feed, max_frames_this_feed);
        return feed_impl(input, completed, frame_limit, consumed, true);
    }

    bool failed() const noexcept { return failed_; }
    bool has_partial_frame() const noexcept { return !header_.empty() || !payload_.empty(); }

private:
    bool feed_impl(std::span<const std::uint8_t> input,
                   std::vector<ServerControlFrame>& completed,
                   std::size_t frame_limit, std::size_t& consumed,
                   bool stop_at_frame_limit) {
        using namespace server_control_frame_detail;
        consumed = 0;
        if (failed_ || limits_.max_frame_bytes == 0 || frame_limit == 0) return false;

        std::size_t offset = 0;
        std::size_t produced = 0;
        while (offset < input.size()) {
            if (stop_at_frame_limit && produced >= frame_limit && header_.empty()) break;
            if (header_.size() < kHeaderBytes) {
                const auto count = std::min(kHeaderBytes - header_.size(), input.size() - offset);
                header_.insert(header_.end(), input.begin() + static_cast<std::ptrdiff_t>(offset),
                               input.begin() + static_cast<std::ptrdiff_t>(offset + count));
                offset += count;
                if (header_.size() < kHeaderBytes) continue;

                const std::span<const std::uint8_t> h(header_);
                const auto raw_kind = h[5];
                const auto payload_size = get_u32(h, 8);
                if (limits_.max_frame_bytes < kHeaderBytes ||
                    get_u32(h, 0) != kMagic || h[4] != kVersion ||
                    !valid_kind(raw_kind) || h[6] != 0 || h[7] != 0 ||
                    payload_size > limits_.max_frame_bytes - kHeaderBytes) {
                    failed_ = true;
                    return false;
                }
                expected_payload_ = payload_size;
                current_kind_ = static_cast<ServerControlFrameKind>(raw_kind);
                payload_.clear();
                payload_.reserve(expected_payload_);
                if (expected_payload_ == 0) {
                    if (produced >= frame_limit) {
                        if (stop_at_frame_limit) break;
                        failed_ = true;
                        return false;
                    }
                    completed.push_back({current_kind_, {}});
                    ++produced;
                    reset_frame();
                }
            }

            if (header_.size() == kHeaderBytes && expected_payload_ > 0) {
                const auto count = std::min(expected_payload_ - payload_.size(), input.size() - offset);
                payload_.insert(payload_.end(), input.begin() + static_cast<std::ptrdiff_t>(offset),
                                input.begin() + static_cast<std::ptrdiff_t>(offset + count));
                offset += count;
                if (payload_.size() == expected_payload_) {
                    if (produced >= frame_limit) {
                        if (stop_at_frame_limit) break;
                        failed_ = true;
                        return false;
                    }
                    completed.push_back({current_kind_, std::move(payload_)});
                    ++produced;
                    reset_frame();
                }
            }
        }
        consumed = offset;
        return true;
    }

    void reset_frame() {
        header_.clear();
        payload_.clear();
        expected_payload_ = 0;
    }

    ServerControlFrameLimits limits_;
    std::vector<std::uint8_t> header_;
    std::vector<std::uint8_t> payload_;
    std::size_t expected_payload_{0};
    ServerControlFrameKind current_kind_{ServerControlFrameKind::Status};
    bool failed_{false};
};

} // namespace dwe::world
