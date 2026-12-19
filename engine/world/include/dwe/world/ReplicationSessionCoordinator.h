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

    bool remove_client(ClientID client) {
        auto it = clients_.find(client.value);
        if (it == clients_.end()) return false;
        sessions_.erase(it->second);
        clients_.erase(it);
        last_send_.erase(client.value);
        replication_.remove_client(client);
        tracker_.remove_client(client);
        return true;
    }

    // Initial synchronization and recovery both use this path.
    ReplicationSendResult send_snapshot(ClientID client) {
        auto session = session_for(client);
        if (!session || !replication_.force_snapshot(client)) return failed_result();
        auto batch = replication_.build(client, entities_, spatial_);
        if (batch.kind != ReplicationKind::Snapshot) return failed_result();
        auto result = send_replication_batch(server_, replication_, client, *session, batch);
        if (result.complete()) {
            if (!tracker_.note_sent(client, batch.sequence, true))
                result.status = dwe::network::SendStatus::Failed;
            else
                last_send_[client.value] = Clock::now();
        }
        return result;
    }

    // Deltas are held until the preceding logical batch has been applied and ACKed.
    ReplicationSendResult send_delta(ClientID client) {
        auto session = session_for(client);
        if (!session || tracker_.snapshot_required(client) ||
            tracker_.has_unacknowledged(client)) return failed_result();
        auto batch = replication_.build(client, entities_, spatial_);
        if (batch.kind != ReplicationKind::Delta) return failed_result();
        auto result = send_replication_batch(server_, replication_, client, *session, batch);
        if (result.complete()) {
            if (!tracker_.note_sent(client, batch.sequence, false))
                result.status = dwe::network::SendStatus::Failed;
            else
                last_send_[client.value] = Clock::now();
        }
        return result;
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
            last_send_.erase(client.value);
            auto result = send_snapshot(client);
            if (!result.complete()) return ReplicationControlStatus::Rejected;
        }
        (void)now;
        return status;
    }

    // Call from the server tick. Timed-out application deliveries are recovered with a
    // new full snapshot; DWEP transport ACKs alone do not satisfy this deadline.
    std::size_t poll_timeouts(Clock::time_point now = Clock::now()) {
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
            if (send_snapshot(client).complete()) ++recovered;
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
};

} // namespace dwe::world
