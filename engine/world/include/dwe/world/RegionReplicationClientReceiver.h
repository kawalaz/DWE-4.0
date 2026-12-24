#pragma once

#include "dwe/world/RegionReplicationEnvelope.h"
#include "dwe/world/ReplicationClientReceiver.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace dwe::world {

enum class RegionReplicationReceiveStatus : std::uint8_t {
    IgnoredWrongSession,
    IgnoredWrongChannel,
    RejectedRegionOrEpoch,
    PendingOrRejected,
    Applied,
    ApplyFailed,
};

// One receiver is scoped to one region. The host supplies the currently authorized
// region/epoch from its authenticated routing or lease assignment and updates it
// synchronously when ownership changes. Envelope validation happens before DWRP
// reaches the chunk assembler.
class RegionReplicationClientReceiver {
public:
    using ApplyFn = ReplicationClientReceiver::ApplyFn;

    explicit RegionReplicationClientReceiver(
        dwe::core::SessionId session_id, RegionID region, std::uint64_t ownership_epoch,
        std::size_t max_pending_batches = 8,
        std::size_t max_buffered_bytes = 2u << 20,
        std::chrono::milliseconds assembly_timeout = std::chrono::milliseconds(1000))
        : session_id_(session_id),
          region_(region),
          ownership_epoch_(ownership_epoch),
          max_pending_batches_(max_pending_batches),
          max_buffered_bytes_(max_buffered_bytes),
          assembly_timeout_(assembly_timeout),
          receiver_(make_receiver()) {
        if (session_id_ == 0 || !region_ || ownership_epoch_ == 0)
            throw std::invalid_argument("region replication receiver requires session, region and epoch");
    }

    // Ownership changes invalidate all incomplete old-epoch chunks and the old
    // sequence baseline. The new owner must provide a fresh snapshot.
    bool update_authority(RegionID region, std::uint64_t ownership_epoch) {
        if (!region || ownership_epoch == 0 ||
            (region == region_ && ownership_epoch < ownership_epoch_)) return false;
        if (region == region_ && ownership_epoch == ownership_epoch_) return true;
        region_ = region;
        ownership_epoch_ = ownership_epoch;
        receiver_ = make_receiver();
        return true;
    }

    RegionReplicationReceiveStatus accept(
        const dwe::core::ChannelMessage& message, const ApplyFn& apply,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        if (message.session_id != session_id_)
            return RegionReplicationReceiveStatus::IgnoredWrongSession;
        if (message.channel != dwe::core::ChannelId::WorldSync)
            return RegionReplicationReceiveStatus::IgnoredWrongChannel;

        RegionReplicationEnvelopeView envelope;
        if (!RegionReplicationEnvelopeCodec::decode_for_epoch(
                message.data, region_, ownership_epoch_, envelope))
            return RegionReplicationReceiveStatus::RejectedRegionOrEpoch;

        dwe::core::ChannelMessage inner = message;
        inner.data.assign(envelope.payload.begin(), envelope.payload.end());
        switch (receiver_->accept(inner, apply, now)) {
        case ReplicationReceiveStatus::IgnoredWrongSession:
            return RegionReplicationReceiveStatus::IgnoredWrongSession;
        case ReplicationReceiveStatus::IgnoredWrongChannel:
            return RegionReplicationReceiveStatus::IgnoredWrongChannel;
        case ReplicationReceiveStatus::PendingOrRejected:
            return RegionReplicationReceiveStatus::PendingOrRejected;
        case ReplicationReceiveStatus::Applied:
            return RegionReplicationReceiveStatus::Applied;
        case ReplicationReceiveStatus::ApplyFailed:
            return RegionReplicationReceiveStatus::ApplyFailed;
        }
        return RegionReplicationReceiveStatus::PendingOrRejected;
    }

    void expire(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        receiver_->expire(now);
    }

    RegionID region() const noexcept { return region_; }
    std::uint64_t ownership_epoch() const noexcept { return ownership_epoch_; }
    std::uint64_t last_applied_sequence() const noexcept { return receiver_->last_applied_sequence(); }
    bool initialized() const noexcept { return receiver_->initialized(); }
    std::size_t pending_batches() const noexcept { return receiver_->pending_batches(); }
    std::size_t pending_bytes() const noexcept { return receiver_->pending_bytes(); }
    std::optional<ReplicationControlMessage> acknowledgement() const {
        auto message = receiver_->acknowledgement();
        if (message) {
            message->region = region_;
            message->ownership_epoch = ownership_epoch_;
        }
        return message;
    }
    std::optional<ReplicationControlMessage> take_resync_request() {
        auto message = receiver_->take_resync_request();
        if (message) {
            message->region = region_;
            message->ownership_epoch = ownership_epoch_;
        }
        return message;
    }

private:
    std::unique_ptr<ReplicationClientReceiver> make_receiver() const {
        return std::make_unique<ReplicationClientReceiver>(
            session_id_, max_pending_batches_, max_buffered_bytes_, assembly_timeout_);
    }

    dwe::core::SessionId session_id_{0};
    RegionID region_{};
    std::uint64_t ownership_epoch_{0};
    std::size_t max_pending_batches_{8};
    std::size_t max_buffered_bytes_{2u << 20};
    std::chrono::milliseconds assembly_timeout_{1000};
    std::unique_ptr<ReplicationClientReceiver> receiver_;
};

} // namespace dwe::world
