#include "dwe/world/RegionReplicationServerBridge.h"

#include <iostream>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) {
            std::cerr << "FAIL: " << message << '\n';
            ++failures;
        }
    };

    RegionAuthority authority;
    WorldRegionDirectory directory;
    RegionMigrationCoordinator migration(authority, directory);
    check(directory.register_server({81}), "register source");
    check(directory.register_server({82}), "register successor");
    check(migration.assign_region({800}, {81}), "assign region");

    RegionRoutingBootstrap bootstrap(migration);
    bootstrap.start();
    check(bootstrap.advance().ready(), "bootstrap is ready");
    RegionRoutingAdmissionGate gate(bootstrap, migration);

    EntityRegistry entities;
    const auto in_region = entities.create(EntityType::Actor, {1}, {800}, {5, 0, 0});
    const auto in_other_region = entities.create(EntityType::Actor, {1}, {801}, {6, 0, 0});
    SpatialHashGrid spatial(10.0);
    spatial.upsert(in_region, {5, 0, 0});
    spatial.upsert(in_other_region, {6, 0, 0});

    ReplicationManager region_replication;
    check(region_replication.add_client({1}, {0, 0, 0}, 100),
          "add region-scoped replication client");
    ReplicationOutbox outbox;
    check(outbox.configure({1}, 1024 * 1024, 1024 * 1024),
          "configure bounded replication outbox");

    const auto first = queue_region_replication_batch(
        gate, {800}, {81}, 1, region_replication, {1},
        entities, spatial, outbox);
    check(first.complete(), "current owner queues region snapshot");
    check(first.batch.kind == ReplicationKind::Snapshot &&
          first.batch.entities.size() == 1 &&
          first.batch.entities.front().id == in_region,
          "region snapshot excludes entities owned by another region");
    check(outbox.queued({1}) > 0, "accepted region batch enters outbox");

    auto queued_packets = outbox.drain({1});
    check(queued_packets.size() == first.send.total_chunks,
          "outbox retains every region envelope chunk");
    if (!queued_packets.empty()) {
        RegionReplicationEnvelopeView envelope;
        check(RegionReplicationEnvelopeCodec::decode_for_epoch(
                  queued_packets.front(), {800}, 1, envelope),
              "queued packet carries the authorized region and ownership epoch");

        ReplicationBatch decoded;
        std::uint16_t chunk_index = 0;
        std::uint16_t chunk_count = 0;
        check(!envelope.payload.empty() &&
              BinaryReplicationCodec::decode(
                  envelope.payload, decoded, &chunk_index, &chunk_count),
              "envelope payload remains a valid bounded DWRP chunk");
        check(decoded.kind == ReplicationKind::Snapshot &&
              decoded.sequence == first.batch.sequence,
              "envelope preserves the inner replication batch identity");

        check(!RegionReplicationEnvelopeCodec::decode_for_epoch(
                  queued_packets.front(), {800}, 2, envelope),
              "receiver-side epoch check rejects a stale owner envelope");
        check(!RegionReplicationEnvelopeCodec::decode_for_epoch(
                  queued_packets.front(), {801}, 1, envelope),
              "receiver-side region check rejects a packet for another region");

        auto malformed = queued_packets.front();
        malformed[4] = 0xff; // unsupported envelope version
        check(!RegionReplicationEnvelopeCodec::decode(malformed, envelope),
              "envelope decoder rejects unsupported versions");
        malformed = queued_packets.front();
        malformed.pop_back();
        check(!RegionReplicationEnvelopeCodec::decode(malformed, envelope),
              "envelope decoder rejects truncated payloads");
    }

    const auto queued_before_rejection = outbox.queued({1});
    const auto stale = queue_region_replication_batch(
        gate, {800}, {81}, 2, region_replication, {1},
        entities, spatial, outbox);
    check(!stale.authorized && !stale.complete(),
          "stale epoch is rejected before building or publishing");
    check(outbox.queued({1}) == queued_before_rejection,
          "stale epoch does not enqueue packets");

    check(migration.begin_migration({800}, {81}, {82}, 1),
          "begin region migration");
    const auto migrating = queue_region_replication_batch(
        gate, {800}, {81}, 1, region_replication, {1},
        entities, spatial, outbox);
    check(!migrating.authorized,
          "migration staging closes source replication publication");
    check(outbox.queued({1}) == queued_before_rejection,
          "migration staging does not enqueue packets");
    check(migration.abort_migration({800}, {81}, 1),
          "abort migration restores source authority");


    check(migration.begin_migration({800}, {81}, {82}, 1),
          "begin migration before authority publication");
    check(migration.commit_migration({800}, {81}, {82}, 1),
          "commit authority lease before client update");
    std::vector<std::uint8_t> authority_wire;
    const auto stale_owner_update = publish_region_authority_update(
        gate, {800}, {81}, 2, [&](std::span<const std::uint8_t> wire) {
            authority_wire.assign(wire.begin(), wire.end());
            return dwe::network::SendStatus::Ok;
        });
    check(stale_owner_update == dwe::network::SendStatus::Failed && authority_wire.empty(),
          "former owner cannot publish authority update after lease transfer");

    std::vector<std::uint8_t> published_updates;
    const auto update_status = publish_region_authority_update(
        gate, {800}, {82}, 2, [&](std::span<const std::uint8_t> wire) {
            published_updates.assign(wire.begin(), wire.end());
            return dwe::network::SendStatus::Ok;
        });
    RegionAuthorityUpdate published;
    check(update_status == dwe::network::SendStatus::Ok &&
          RegionAuthorityUpdateCodec::decode(published_updates, published) &&
          published.region == RegionID{800} && published.ownership_epoch == 2,
          "new owner publishes DWLU only after committed lease transfer");

    check(queue_region_authority_update(
              gate, {800}, {82}, 2, outbox, {1}, ReplicationPriority::Normal) ==
              dwe::network::SendStatus::Ok,
          "new owner queues DWLU in the client replication outbox");
    check(region_replication.force_snapshot({1}),
          "handoff invalidates the old owner's replication baseline");
    const auto successor_snapshot = queue_region_replication_batch(
        gate, {800}, {82}, 2, region_replication, {1},
        entities, spatial, outbox, ReplicationPriority::Normal);
    check(successor_snapshot.complete(),
          "new owner queues its first snapshot after the authority fence");
    const auto handoff_packets = outbox.drain({1});
    check(handoff_packets.size() == 2,
          "handoff fence and first successor snapshot are both queued");
    if (handoff_packets.size() == 2) {
        RegionAuthorityUpdate ordered_update;
        check(RegionAuthorityUpdateCodec::decode(handoff_packets[0], ordered_update) &&
              ordered_update.region == RegionID{800} &&
              ordered_update.ownership_epoch == 2,
              "outbox preserves DWLU as the first packet in the handoff lane");
        RegionReplicationEnvelopeView successor_envelope;
        check(RegionReplicationEnvelopeCodec::decode_for_epoch(
                  handoff_packets[1], {800}, 2, successor_envelope),
              "successor snapshot follows DWLU with the committed epoch");
        ReplicationBatch successor_batch;
        check(BinaryReplicationCodec::decode(successor_envelope.payload, successor_batch) &&
              successor_batch.kind == ReplicationKind::Snapshot &&
              successor_batch.sequence == successor_snapshot.batch.sequence,
              "second packet is the successor's initial snapshot");
    }

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region replication publication tests: PASS\n";
    return failures ? 1 : 0;
}
