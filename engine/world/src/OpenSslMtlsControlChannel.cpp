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
    if (!connection_.valid() || !connection_.handshake_complete() ||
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
        close();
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
    if (!connection_.valid()) return {ControlChannelStatus::Closed};
    if (!connection_.handshake_complete()) return {ControlChannelStatus::Error};

    std::array<std::uint8_t, kReadChunkBytes> buffer{};
    // Every complete DWSC frame consumes at least its 12-byte header. Restrict
    // this TLS read to the remaining frame budget so a legitimate burst cannot
    // be mistaken for a protocol violation by the bounded decoder.
    const auto frame_budget = max_frames_this_feed == 0
        ? limits_.frames.max_frames_per_feed
        : std::min(max_frames_this_feed, limits_.frames.max_frames_per_feed);
    if (frame_budget == 0) {
        close();
        return {ControlChannelStatus::ProtocolError};
    }
    const auto read_limit = frame_budget > kReadChunkBytes / 12
        ? kReadChunkBytes
        : frame_budget * 12;
    const auto result = connection_.read(
        std::span<std::uint8_t>(buffer.data(), read_limit));
    if (result.status == MtlsIoStatus::WantRead)
        return {ControlChannelStatus::WantRead, 0, 0, result.ssl_error, result.native_error};
    if (result.status == MtlsIoStatus::WantWrite)
        return {ControlChannelStatus::WantWrite, 0, 0, result.ssl_error, result.native_error};
    if (result.status == MtlsIoStatus::Closed) {
        const bool partial = decoder_.has_partial_frame();
        close();
        return {partial ? ControlChannelStatus::ProtocolError : ControlChannelStatus::Closed,
                0, 0, result.ssl_error, result.native_error};
    }
    if (result.status != MtlsIoStatus::Complete || result.bytes == 0 ||
        result.bytes > buffer.size()) {
        close();
        return {ControlChannelStatus::Error, 0, 0, result.ssl_error, result.native_error};
    }

    // Do not publish any frame from a feed until the entire read has passed validation.
    // The decoder may have emitted earlier frames before detecting a later bad frame.
    std::vector<ServerControlFrame> decoded;
    if (!decoder_.feed(std::span<const std::uint8_t>(buffer.data(), result.bytes),
                       decoded, frame_budget)) {
        close();
        return {ControlChannelStatus::ProtocolError, result.bytes, 0,
                result.ssl_error, result.native_error};
    }
    const auto frame_count = decoded.size();
    completed.insert(completed.end(),
                     std::make_move_iterator(decoded.begin()),
                     std::make_move_iterator(decoded.end()));
    return {ControlChannelStatus::Progress, result.bytes, frame_count, 0, 0};
}

void OpenSslMtlsControlChannel::close() noexcept {
    connection_.close();
    writes_.clear();
    queued_bytes_ = 0;
}

} // namespace dwe::world
