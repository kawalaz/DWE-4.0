#include "dwe/world/OpenSslMtlsControlChannel.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <utility>

namespace dwe::world {

OpenSslMtlsControlChannel::OpenSslMtlsControlChannel(
    dwe::network::TcpSocket&& socket, SSL_CTX* context, MtlsConnectionRole role,
    OpenSslMtlsControlChannelLimits limits, std::string server_name)
    : connection_(std::move(socket), context, role, std::move(server_name)),
      limits_(limits), decoder_(limits.frames) {}

bool OpenSslMtlsControlChannel::queue(const ServerControlFrame& frame) {
    if (shutting_down_ || !connection_.valid() || !connection_.handshake_complete() ||
        limits_.max_write_chunk_bytes == 0 ||
        limits_.max_pending_frames == 0 || limits_.max_pending_bytes == 0 ||
        writes_.size() >= limits_.max_pending_frames) return false;

    auto encoded = ServerControlFrameCodec::encode(frame, limits_.frames);
    if (!encoded || encoded->empty() ||
        encoded->size() > limits_.max_pending_bytes -
            std::min(queued_bytes_, limits_.max_pending_bytes)) return false;

    queued_bytes_ += encoded->size();
    writes_.push_back({std::move(*encoded), 0, 0});
    return true;
}

ControlChannelResult OpenSslMtlsControlChannel::pump_write() {
    if (shutting_down_) return {ControlChannelStatus::Closed};
    if (!connection_.valid()) return {ControlChannelStatus::Closed};
    if (!connection_.handshake_complete()) return {ControlChannelStatus::Error};
    if (writes_.empty()) return {ControlChannelStatus::Idle};

    auto& pending = writes_.front();
    const auto remaining = pending.bytes.size() - pending.offset;
    if (pending.retry_size == 0)
        pending.retry_size = std::min(remaining, limits_.max_write_chunk_bytes);
    if (pending.retry_size == 0) return {ControlChannelStatus::Error};

    const auto result = connection_.write(std::span<const std::uint8_t>(
        pending.bytes.data() + pending.offset, pending.retry_size));
    if (result.status == MtlsIoStatus::WantRead)
        return {ControlChannelStatus::WantRead, 0, 0, result.ssl_error, result.native_error};
    if (result.status == MtlsIoStatus::WantWrite)
        return {ControlChannelStatus::WantWrite, 0, 0, result.ssl_error, result.native_error};
    if (result.status == MtlsIoStatus::Closed) {
        // Keep SSL alive so the manager can send the reciprocal close_notify.
        return {ControlChannelStatus::Closed, 0, 0, result.ssl_error, result.native_error};
    }
    if (result.status != MtlsIoStatus::Complete || result.bytes == 0 ||
        result.bytes > pending.retry_size) {
        close();
        return {ControlChannelStatus::Error, 0, 0, result.ssl_error, result.native_error};
    }

    pending.offset += result.bytes;
    queued_bytes_ -= result.bytes;
    pending.retry_size = 0;
    if (pending.offset == pending.bytes.size()) writes_.pop_front();
    return {ControlChannelStatus::Progress, result.bytes, 0, 0, 0};
}

ControlChannelResult OpenSslMtlsControlChannel::pump_read(
    std::vector<ServerControlFrame>& completed, std::size_t max_frames_this_feed) {
    if (shutting_down_) return {ControlChannelStatus::Closed};
    if (!connection_.valid()) return {ControlChannelStatus::Closed};
    if (!connection_.handshake_complete()) return {ControlChannelStatus::Error};

    const auto frame_budget = max_frames_this_feed == 0
        ? limits_.frames.max_frames_per_feed
        : std::min(max_frames_this_feed, limits_.frames.max_frames_per_feed);
    if (frame_budget == 0) {
        close();
        return {ControlChannelStatus::ProtocolError};
    }

    std::vector<ServerControlFrame> decoded;
    if (!pending_read_bytes_.empty()) {
        std::size_t consumed = 0;
        if (!decoder_.feed_some(pending_read_bytes_, decoded, frame_budget, consumed)) {
            close();
            return {ControlChannelStatus::ProtocolError};
        }
        pending_read_bytes_.erase(
            pending_read_bytes_.begin(),
            pending_read_bytes_.begin() + static_cast<std::ptrdiff_t>(consumed));
        if (!pending_read_bytes_.empty() || !decoded.empty()) {
            const auto frame_count = decoded.size();
            completed.insert(completed.end(),
                             std::make_move_iterator(decoded.begin()),
                             std::make_move_iterator(decoded.end()));
            return {ControlChannelStatus::Progress, consumed, frame_count, 0, 0};
        }
    }

    std::array<std::uint8_t, kReadChunkBytes> buffer{};
    const auto result = connection_.read(buffer);
    if (result.status == MtlsIoStatus::WantRead)
        return {ControlChannelStatus::WantRead, 0, 0, result.ssl_error, result.native_error};
    if (result.status == MtlsIoStatus::WantWrite)
        return {ControlChannelStatus::WantWrite, 0, 0, result.ssl_error, result.native_error};
    if (result.status == MtlsIoStatus::Closed) {
        const bool partial = decoder_.has_partial_frame();
        if (partial) close();
        // Keep the TLS object alive on a clean close_notify. The manager must
        // complete the reciprocal close_notify exchange before releasing the socket.
        return {partial ? ControlChannelStatus::ProtocolError : ControlChannelStatus::Closed,
                0, 0, result.ssl_error, result.native_error};
    }
    if (result.status != MtlsIoStatus::Complete || result.bytes == 0 ||
        result.bytes > buffer.size()) {
        close();
        return {ControlChannelStatus::Error, 0, 0, result.ssl_error, result.native_error};
    }

    // Decode at most the remaining event budget. Retain the unread suffix locally
    // and drain it before performing another TLS read on the next poll.
    std::size_t consumed = 0;
    if (!decoder_.feed_some(
            std::span<const std::uint8_t>(buffer.data(), result.bytes),
            decoded, frame_budget, consumed)) {
        close();
        return {ControlChannelStatus::ProtocolError, result.bytes, 0,
                result.ssl_error, result.native_error};
    }
    if (consumed < result.bytes) {
        pending_read_bytes_.assign(
            buffer.begin() + static_cast<std::ptrdiff_t>(consumed),
            buffer.begin() + static_cast<std::ptrdiff_t>(result.bytes));
    }

    const auto frame_count = decoded.size();
    completed.insert(completed.end(),
                     std::make_move_iterator(decoded.begin()),
                     std::make_move_iterator(decoded.end()));
    return {ControlChannelStatus::Progress, result.bytes, frame_count, 0, 0};
}

ControlChannelResult OpenSslMtlsControlChannel::pump_shutdown() {
    if (!shutting_down_) return {ControlChannelStatus::Error};
    if (!connection_.valid()) return {ControlChannelStatus::Closed};
    const auto result = connection_.advance_shutdown();
    switch (result.status) {
    case MtlsIoStatus::Closed:
        return {ControlChannelStatus::Closed, 0, 0, result.ssl_error, result.native_error};
    case MtlsIoStatus::WantRead:
        return {ControlChannelStatus::WantRead, 0, 0, result.ssl_error, result.native_error};
    case MtlsIoStatus::WantWrite:
        return {ControlChannelStatus::WantWrite, 0, 0, result.ssl_error, result.native_error};
    case MtlsIoStatus::Complete:
        return {ControlChannelStatus::Closed, 0, 0, result.ssl_error, result.native_error};
    case MtlsIoStatus::Error:
        return {ControlChannelStatus::Error, 0, 0, result.ssl_error, result.native_error};
    }
    return {ControlChannelStatus::Error};
}

void OpenSslMtlsControlChannel::begin_shutdown() noexcept {
    if (shutting_down_) return;
    shutting_down_ = true;
    writes_.clear();
    pending_read_bytes_.clear();
    queued_bytes_ = 0;
}

void OpenSslMtlsControlChannel::close() noexcept {
    connection_.close();
    writes_.clear();
    pending_read_bytes_.clear();
    queued_bytes_ = 0;
}

} // namespace dwe::world
