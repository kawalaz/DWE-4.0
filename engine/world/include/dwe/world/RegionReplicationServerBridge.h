#pragma once

#include "dwe/world/RegionRoutingAdmissionGate.h"
#include "dwe/world/ReplicationServerBridge.h"

namespace dwe::world {

struct RegionReplicationPublishResult {
    bool authorized{false};
    ReplicationBatch batch{};
    ReplicationSendResult send{};

    bool complete() const noexcept {
        return authorized && send.complete();
    }
};

// Build and admit one region's DWRP batch only while this server still owns the
// exact lease epoch. The ReplicationManager must be dedicated to this region;
// sharing its per-client revision baseline with another region would make
// region-local despawn tracking ambiguous.
inline RegionReplicationPublishResult queue_region_replication_batch(
    const RegionRoutingAdmissionGate& gate,
    RegionID region,
    ServerID local_server,
    std::uint64_t expected_epoch,
    ReplicationManager& region_replication,
    ClientID client,
    const EntityRegistry& entities,
    const SpatialHashGrid& spatial,
    ReplicationOutbox& outbox,
    ReplicationPriority priority = ReplicationPriority::Normal) {
    RegionReplicationPublishResult result;
    gate.commit_if_authoritative(
        region, local_server, expected_epoch,
        [&](RegionID, ServerID, std::uint64_t) {
            result.authorized = true;
            result.batch = region_replication.build_region(
                client, region, entities, spatial);
            result.send = queue_replication_batch(
                outbox, region_replication, client, result.batch, priority);
            return result.send.complete();
        });
    return result;
}

} // namespace dwe::world
