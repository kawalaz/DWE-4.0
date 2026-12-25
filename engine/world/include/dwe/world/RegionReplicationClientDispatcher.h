#pragma once

#include "dwe/network/ClientConnection.h"
#include "dwe/world/RegionReplicationClientReceiver.h"
#include "dwe/world/RegionAuthorityUpdate.h"
#include "dwe/world/ReplicationControl.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

namespace dwe::world {

// Owns the client-side dispatch boundary for one region replication stream.
// Call dispatch(), update_authority() and expire() from the same serialized
// client/world thread. Non-WorldSync messages are returned to the host so this
// adapter never consumes unrelated application traffic.
struct RegionReplicationDispatchResult {
    std::size_t drained_messages{0};
    std::size_t world_sync_messages{0};
    std::size_t applied_batches{0};
    std::size_t rejected_envelopes{0};
    std::size_t pending_or_failed_batches{0};
    std::size_t control_messages_queued{0};
    std::size_t control_send_failures{0};
    std::size_t authority_updates_applied{0};
    std::size_t authority_updates_ignored{0};
    std::size_t authority_updates_rejected{0};
    std::vector<dwe::core::ChannelMessage> unhandled_messages;
};

class RegionReplicationClientDispatcher {
public:
    using ApplyFn = RegionReplicationClientReceiver::ApplyFn;

    RegionReplicationClientDispatcher(
        dwe::network::ClientConnection& connection,
        RegionID region, std::uint64_t ownership_epoch,
        std::size_t max_pending_batches = 8,
        std::size_t max_buffered_bytes = 2u << 20,
        std::chrono::milliseconds assembly_timeout = std::chrono::milliseconds(1000))
        : connection_(connection),
          receiver_(connection.session_id(), region, ownership_epoch,
                    max_pending_batches, max_buffered_bytes, assembly_timeout) {
        if (!connection_.connected())
            throw std::invalid_argument("region replication dispatcher requires a connected client");
    }

    // Drain and dispatch all currently delivered messages. Complete batches are
    // applied atomically by apply; application ACKs and resync requests are sent
    // on Control and retained for retry if the send queue refuses them.
    RegionReplicationDispatchResult dispatch(const ApplyFn& apply) {
        RegionReplicationDispatchResult result;
        std::vector<dwe::core::ChannelMessage> delivered;
        connection_.drain_delivered(delivered);
        result.drained_messages = delivered.size();

        for (const auto& message : delivered) {
            if (message.channel != dwe::core::ChannelId::WorldSync) {
                result.unhandled_messages.push_back(message);
                continue;
            }

            ++result.world_sync_messages;
            if (RegionAuthorityUpdateCodec::has_magic(message.data)) {
                RegionAuthorityUpdate update;
                if (!RegionAuthorityUpdateCodec::decode(message.data, update) ||
                    update.region != receiver_.region()) {
                    ++result.authority_updates_rejected;
                } else if (update.ownership_epoch < receiver_.ownership_epoch()) {
                    ++result.authority_updates_rejected;
                } else if (update.ownership_epoch == receiver_.ownership_epoch()) {
                    ++result.authority_updates_ignored;
                } else if (update_authority(update.region, update.ownership_epoch)) {
                    ++result.authority_updates_applied;
                } else {
                    ++result.authority_updates_rejected;
                }
                continue;
            }

            const auto status = receiver_.accept(message, apply);
            switch (status) {
            case RegionReplicationReceiveStatus::Applied:
                ++result.applied_batches;
                pending_ack_ = receiver_.acknowledgement();
                break;
            case RegionReplicationReceiveStatus::RejectedRegionOrEpoch:
                ++result.rejected_envelopes;
                break;
            case RegionReplicationReceiveStatus::PendingOrRejected:
            case RegionReplicationReceiveStatus::ApplyFailed:
                ++result.pending_or_failed_batches;
                break;
            case RegionReplicationReceiveStatus::IgnoredWrongSession:
            case RegionReplicationReceiveStatus::IgnoredWrongChannel:
                ++result.pending_or_failed_batches;
                break;
            }
            capture_resync_request();
        }

        flush_control(result);
        return result;
    }

    // Must be ordered with dispatch() on the same consumer thread. A changed
    // authority invalidates pending control messages tied to the old sequence.
    bool update_authority(RegionID region, std::uint64_t ownership_epoch) {
        if (region != receiver_.region() || ownership_epoch == 0 ||
            ownership_epoch < receiver_.ownership_epoch()) return false;
        if (ownership_epoch == receiver_.ownership_epoch()) return true;
        if (!receiver_.update_authority(region, ownership_epoch)) return false;
        pending_ack_.reset();
        pending_resync_.reset();
        return true;
    }

    void expire(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) {
        receiver_.expire(now);
        capture_resync_request();
    }

    // Retry queued application control messages when the host's send queue has
    // recovered, even if no new WorldSync message arrived in this dispatch.
    RegionReplicationDispatchResult flush_pending_control() {
        RegionReplicationDispatchResult result;
        flush_control(result);
        return result;
    }

    RegionID region() const noexcept { return receiver_.region(); }
    std::uint64_t ownership_epoch() const noexcept { return receiver_.ownership_epoch(); }
    std::uint64_t last_applied_sequence() const noexcept {
        return receiver_.last_applied_sequence();
    }
    bool initialized() const noexcept { return receiver_.initialized(); }
    std::size_t pending_batches() const noexcept { return receiver_.pending_batches(); }
    std::size_t pending_bytes() const noexcept { return receiver_.pending_bytes(); }

private:
    void capture_resync_request() {
        if (auto request = receiver_.take_resync_request())
            pending_resync_ = *request;
    }

    void flush_control(RegionReplicationDispatchResult& result) {
        if (pending_resync_) {
            const auto wire = ReplicationControlCodec::encode(*pending_resync_);
            const auto status = connection_.send(dwe::core::ChannelId::Control, wire);
            if (status == dwe::network::SendStatus::Ok) {
                pending_resync_.reset();
                ++result.control_messages_queued;
            } else {
                ++result.control_send_failures;
            }
        }

        if (pending_ack_) {
            const auto wire = ReplicationControlCodec::encode(*pending_ack_);
            const auto status = connection_.send(dwe::core::ChannelId::Control, wire);
            if (status == dwe::network::SendStatus::Ok) {
                pending_ack_.reset();
                ++result.control_messages_queued;
            } else {
                ++result.control_send_failures;
            }
        }
    }

    dwe::network::ClientConnection& connection_;
    RegionReplicationClientReceiver receiver_;
    std::optional<ReplicationControlMessage> pending_ack_;
    std::optional<ReplicationControlMessage> pending_resync_;
};

} // namespace dwe::world
