#pragma once

#include "dwe/world/ReplicationServerBridge.h"
#include "dwe/world/ReplicationControl.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace dwe::world {

// Server-side application delivery coordinator. The caller registers the authenticated
// DWEP session with its ClientID; client-supplied payloads never select their own identity.
// At most one logical batch is outstanding per client. A resync or ACK timeout resets the
// replication baseline and automatically sends a fresh Snapshot.
class ReplicationSessionCoordinator {
public:
    using Clock = std::chrono::steady_clock;

    ReplicationSessionCoordinator(
        dwe::network::Server& server,
        ReplicationManager& replication,
        const EntityRegistry& entities,
        const SpatialHashGrid& spatial,
        std::chrono::milliseconds acknowledgement_timeout = std::chrono::seconds(3))
        : server_(server), replication_(replication), entities_(entities), spatial_(spatial),
          acknowledgement_timeout_(acknowledgement_timeout) {
        if (acknowledgement_timeout_ <= std::chrono::milliseconds::zero())
            throw std::invalid_argument("ACK timeout must be positive");
    }

    bool add_client(ClientID client, dwe::core::SessionId session,
                    Vec3 position, double view_distance) {
        if (!client || session == 0 || sessions_.contains(session) ||
            clients_.contains(client.value)) return false;
        if (!replication_.add_client(client, position, view_distance)) return false;
        if (!tracker_.add_client(client)) {
            replication_.remove_client(client);
            return false;
        }
        sessions_.emplace(session, client);
        clients_.emplace(client.value, session);
        return true;
    }

    // Region-scoped hosts bind the delivery tracker to the same authority
    // epoch carried by the client's Control-channel ACK/resync messages.
    bool set_client_scope(ClientID client, RegionID region,
                          std::uint64_t ownership_epoch) {
        if (tracker_.scope_matches(client, region, ownership_epoch)) return true;
        // Preflight both state owners before mutating either one. In particular, a
        // missing ReplicationManager client must not advance the ACK tracker's epoch.
        if (!tracker_.can_set_scope(client, region, ownership_epoch) ||
            !replication_.force_snapshot(client)) return false;
        if (!tracker_.set_scope(client, region, ownership_epoch)) return false;
        pending_batches_.erase(client.value);
        last_send_.erase(client.value);
        return true;
    }

    bool remove_client(ClientID client) {
        auto it = clients_.find(client.value);
        if (it == clients_.end()) return false;
        sessions_.erase(it->second);
        clients_.erase(it);
        last_send_.erase(client.value);
        pending_batches_.erase(client.value);
        replication_.remove_client(client);
        tracker_.remove_client(client);
        return true;
    }

    // Initial synchronization and recovery both use this path. If transport admission
    // fails partway through a chunked batch, the exact same logical batch is retained and
    // retried; a new sequence is never allocated for a retry.
    ReplicationSendResult send_snapshot(ClientID client,
                                        Clock::time_point now = Clock::now()) {
        auto pending = pending_batches_.find(client.value);
        if (pending == pending_batches_.end()) {
            if (!replication_.force_snapshot(client)) return failed_result();
            auto batch = replication_.build(client, entities_, spatial_);
            if (batch.kind != ReplicationKind::Snapshot) return failed_result();
            pending_batches_.emplace(client.value, std::move(batch));
        } else if (pending->second.kind != ReplicationKind::Snapshot) {
            return failed_result();
        }
        return transmit_pending(client, now);
    }

    // Deltas are held until the preceding logical batch has been applied and ACKed.
    // Failed transport sends retain the same batch for retry through flush_pending().
    ReplicationSendResult send_delta(ClientID client,
                                     Clock::time_point now = Clock::now()) {
        auto pending = pending_batches_.find(client.value);
        if (pending == pending_batches_.end()) {
            if (tracker_.snapshot_required(client) ||
                tracker_.has_unacknowledged(client)) return failed_result();
            auto batch = replication_.build(client, entities_, spatial_);
            if (batch.kind != ReplicationKind::Delta) return failed_result();
            pending_batches_.emplace(client.value, std::move(batch));
        } else if (pending->second.kind != ReplicationKind::Delta) {
            return failed_result();
        }
        return transmit_pending(client, now);
    }

    // Retry batches that were only partially admitted by the transport.
    std::size_t flush_pending(Clock::time_point now = Clock::now()) {
        std::vector<ClientID> pending;
        pending.reserve(pending_batches_.size());
        for (const auto& entry : pending_batches_)
            pending.push_back(ClientID{entry.first});
        std::size_t completed = 0;
        for (const auto client : pending)
            if (transmit_pending(client, now).complete()) ++completed;
        return completed;
    }

    ReplicationControlStatus handle_message(
        const dwe::core::ChannelMessage& message,
        Clock::time_point now = Clock::now()) {
        auto session = sessions_.find(message.session_id);
        if (session == sessions_.end()) return ReplicationControlStatus::Rejected;

        const auto client = session->second;
        const auto status = process_replication_control(tracker_, client, message);
        if (status == ReplicationControlStatus::Acknowledged) {
            if (!tracker_.has_unacknowledged(client))
                last_send_.erase(client.value);
        } else if (status == ReplicationControlStatus::ResyncRequested) {
            const auto pending = pending_batches_.find(client.value);
            const bool snapshot_pending =
                pending != pending_batches_.end() &&
                pending->second.kind == ReplicationKind::Snapshot;
            // A repeated request must not replace a snapshot that is already in
            // flight. If transport admission was partial, retry the same batch.
            if (snapshot_pending) {
                if (!send_snapshot(client, now).complete())
                    return ReplicationControlStatus::Rejected;
                return status;
            }
            if (tracker_.snapshot_in_flight(client)) return status;

            last_send_.erase(client.value);
            pending_batches_.erase(client.value);
            auto result = send_snapshot(client, now);
            if (!result.complete()) return ReplicationControlStatus::Rejected;
        }
        return status;
    }

    // Call from the server tick. Timed-out application deliveries are recovered with a
    // new full snapshot; DWEP transport ACKs alone do not satisfy this deadline.
    std::size_t poll_timeouts(Clock::time_point now = Clock::now()) {
        flush_pending(now);
        std::vector<ClientID> timed_out;
        timed_out.reserve(last_send_.size());
        for (const auto& entry : last_send_) {
            if (now - entry.second >= acknowledgement_timeout_)
                timed_out.push_back(ClientID{entry.first});
        }

        std::size_t recovered = 0;
        for (const auto client : timed_out) {
            const auto acknowledged = tracker_.last_acknowledged(client);
            if (acknowledged == UINT64_MAX ||
                !tracker_.request_resync(client, acknowledged + 1)) continue;
            last_send_.erase(client.value);
            pending_batches_.erase(client.value);
            if (send_snapshot(client, now).complete()) ++recovered;
        }
        return recovered;
    }

    bool snapshot_required(ClientID client) const noexcept {
        return tracker_.snapshot_required(client);
    }
    bool has_unacknowledged(ClientID client) const noexcept {
        return tracker_.has_unacknowledged(client);
    }
    std::uint64_t last_acknowledged(ClientID client) const noexcept {
        return tracker_.last_acknowledged(client);
    }
    std::size_t client_count() const noexcept { return clients_.size(); }

private:
    std::optional<dwe::core::SessionId> session_for(ClientID client) const {
        auto it = clients_.find(client.value);
        if (it == clients_.end()) return std::nullopt;
        return it->second;
    }

    ReplicationSendResult transmit_pending(ClientID client, Clock::time_point sent_at) {
        auto session = session_for(client);
        auto pending = pending_batches_.find(client.value);
        if (!session || pending == pending_batches_.end()) return failed_result();
        const auto batch = pending->second;
        auto result = send_replication_batch(server_, replication_, client, *session, batch);
        if (result.complete()) {
            if (!tracker_.note_sent(client, batch.sequence,
                                    batch.kind == ReplicationKind::Snapshot)) {
                result.status = dwe::network::SendStatus::Failed;
                return result;
            }
            pending_batches_.erase(pending);
            last_send_[client.value] = sent_at;
        }
        return result;
    }

    static ReplicationSendResult failed_result() {
        ReplicationSendResult result;
        result.status = dwe::network::SendStatus::Failed;
        return result;
    }

    dwe::network::Server& server_;
    ReplicationManager& replication_;
    const EntityRegistry& entities_;
    const SpatialHashGrid& spatial_;
    std::chrono::milliseconds acknowledgement_timeout_;
    ReplicationAckTracker tracker_;
    std::unordered_map<dwe::core::SessionId, ClientID> sessions_;
    std::unordered_map<std::uint64_t, dwe::core::SessionId> clients_;
    std::unordered_map<std::uint64_t, Clock::time_point> last_send_;
    std::unordered_map<std::uint64_t, ReplicationBatch> pending_batches_;
};

} // namespace dwe::world
