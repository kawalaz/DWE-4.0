#include "dwe/network/ClientConnection.h"
#include "dwe/network/Server.h"
#include "dwe/network/UdpTransport.h"
#include "dwe/world/ReplicationClientReceiver.h"
#include "dwe/world/ReplicationServerBridge.h"
#include "dwe/world/ReplicationSessionCoordinator.h"
#include "dwe/world/RegionHandoffCoordinator.h"
#include "dwe/world/RegionReplicationInterestRegistry.h"

#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace std::chrono_literals;
using namespace dwe::core;
using namespace dwe::network;
using namespace dwe::world;

namespace {
int failures = 0;

void check(bool value, const char* message) {
    if (!value) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}

bool pump_until(Server& server, ClientConnection& client,
                const std::function<bool()>& done,
                std::chrono::milliseconds timeout = 4000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        server.poll();
        client.update();
        if (done()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return done();
}
}

int main() {
    ServerConfig server_config;
    server_config.port = 0;
    server_config.receive_timeout_ms = 0;
    server_config.echo = false;
    server_config.connection.rate = RateLimitConfig::unlimited();

    auto server_transport = std::make_unique<UdpTransport>();
    Server server(std::move(server_transport), server_config);
    std::string error;
    check(server.start(&error), "server starts on loopback");

    UdpTransport client_transport;
    check(client_transport.open(0, &error), "client transport opens");

    ClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = server.port();
    ClientConnection client(client_transport, client_config);
    client.connect();
    check(pump_until(server, client, [&] { return client.connected(); }),
          "client completes authenticated handshake");
    if (!client.connected()) return EXIT_FAILURE;

    constexpr ClientID client_id{77};
    ReplicationManager manager;
    EntityRegistry registry;
    SpatialHashGrid spatial;
    const auto entity_id = registry.create(EntityType::Actor, {1}, {1}, {10, 0, 0});
    spatial.upsert(entity_id, {10, 0, 0});

    ReplicationSessionCoordinator coordinator(server, manager, registry, spatial, 500ms);
    check(coordinator.add_client(client_id, client.session_id(), {0, 0, 0}, 500),
          "authenticated replication session registered");
    auto last_control_status = ReplicationControlStatus::Malformed;
    server.set_message_handler([&](Server&, const ChannelMessage& message) {
        last_control_status = coordinator.handle_message(message);
    });
    const auto foreign_ack = ReplicationControlCodec::encode(
        {ReplicationControlKind::Acknowledgement, 1});
    const ChannelMessage foreign_session_message{
        client.session_id() + 1, ChannelId::Control, foreign_ack};
    check(coordinator.handle_message(foreign_session_message) ==
              ReplicationControlStatus::Rejected,
          "unknown authenticated session cannot acknowledge another client");

    ReplicationClientReceiver receiver(client.session_id());
    std::unordered_map<std::uint64_t, ReplicatedEntity> client_world;
    std::size_t applied_batches = 0;
    const auto apply = [&](const ReplicationBatch& batch) {
        if (batch.kind == ReplicationKind::Snapshot) client_world.clear();
        for (const auto& entity : batch.entities) client_world[entity.id.value] = entity;
        for (const auto id : batch.despawns) client_world.erase(id.value);
        ++applied_batches;
        return true;
    };
    const auto consume = [&] {
        std::vector<ChannelMessage> delivered;
        client.drain_delivered(delivered);
        for (const auto& message : delivered) receiver.accept(message, apply);
    };

    const auto snapshot_send = coordinator.send_snapshot(client_id);
    check(snapshot_send.complete(), "initial snapshot accepted and tracked for application ACK");
    check(pump_until(server, client, [&] {
        consume();
        return applied_batches == 1;
    }), "complete snapshot delivered over authenticated reliable WorldSync");
    check(client_world.size() == 1 && client_world.contains(entity_id.value),
          "client world contains snapshot entity");
    check(receiver.last_applied_sequence() > 0,
          "client receiver commits snapshot sequence");
    check(!coordinator.send_delta(client_id).complete(),
          "server blocks Delta until initial Snapshot application ACK");
    const auto snapshot_ack = receiver.acknowledgement();
    check(snapshot_ack.has_value(), "receiver exposes application ACK after snapshot apply");
    const auto snapshot_ack_wire = ReplicationControlCodec::encode(*snapshot_ack);
    check(client.send(ChannelId::Control, snapshot_ack_wire) == SendStatus::Ok,
          "client queues snapshot application ACK on Control");
    check(pump_until(server, client, [&] {
        return coordinator.last_acknowledged(client_id) == receiver.last_applied_sequence();
    }), "server receives application ACK for applied snapshot");

    check(registry.update(entity_id, {25, 0, 0}, {2, 0, 0}), "server entity updated");
    spatial.upsert(entity_id, {25, 0, 0});
    const auto delta_send = coordinator.send_delta(client_id);
    check(delta_send.complete(), "delta sent only after snapshot application ACK");
    check(pump_until(server, client, [&] {
        consume();
        return applied_batches == 2;
    }), "delta delivered over reliable WorldSync");
    check(client_world.contains(entity_id.value) &&
          client_world.at(entity_id.value).state.position.x == 25.0,
          "client applies updated entity state");
    const auto delta_sequence = receiver.last_applied_sequence();
    check(delta_sequence > 0, "client receiver advances after delta");
    const auto delta_ack = receiver.acknowledgement();
    check(delta_ack.has_value(), "receiver exposes application ACK after delta apply");
    const auto delta_ack_wire = ReplicationControlCodec::encode(*delta_ack);
    check(client.send(ChannelId::Control, delta_ack_wire) == SendStatus::Ok,
          "client queues delta application ACK on Control");
    check(pump_until(server, client, [&] {
        return coordinator.last_acknowledged(client_id) == receiver.last_applied_sequence();
    }), "server receives application ACK for applied delta");

    const auto resync_wire = ReplicationControlCodec::encode(
        {ReplicationControlKind::ResyncRequest, delta_sequence + 1});
    check(client.send(ChannelId::Control, resync_wire) == SendStatus::Ok,
          "client queues sequence-gap resync request on Control");
    check(pump_until(server, client, [&] {
        consume();
        return applied_batches == 3;
    }), "server automatically sends a replacement snapshot after resync");
    check(receiver.last_applied_sequence() > delta_sequence,
          "replacement snapshot advances the receiver sequence");
    check(client_world.contains(entity_id.value) &&
          client_world.at(entity_id.value).state.position.x == 25.0,
          "replacement snapshot restores the current world state");

    // A delayed delta from the pre-resync stream must not roll the receiver back
    // after the replacement snapshot establishes its newer sequence baseline.
    const auto replacement_sequence = receiver.last_applied_sequence();
    ReplicationBatch delayed_delta;
    delayed_delta.kind = ReplicationKind::Delta;
    delayed_delta.sequence = delta_sequence + 1;
    ReplicatedEntity stale_entity;
    stale_entity.id = entity_id;
    stale_entity.type = EntityType::Actor;
    stale_entity.state.position = {999, 0, 0};
    stale_entity.state.revision = 99;
    delayed_delta.entities.push_back(stale_entity);
    const auto delayed_chunks = BinaryReplicationCodec::encode(delayed_delta);
    check(!delayed_chunks.empty(), "encode delayed pre-resync delta");
    for (const auto& chunk : delayed_chunks)
        check(server.send(client.session_id(), ChannelId::WorldSync, chunk) == SendStatus::Ok,
              "server queues delayed pre-resync delta after replacement snapshot");
    bool delayed_delta_delivered = false;
    ReplicationReceiveStatus delayed_delta_status =
        ReplicationReceiveStatus::PendingOrRejected;
    check(pump_until(server, client, [&] {
        std::vector<ChannelMessage> delivered;
        client.drain_delivered(delivered);
        for (const auto& message : delivered) {
            delayed_delta_delivered = true;
            delayed_delta_status = receiver.accept(message, apply);
        }
        return delayed_delta_delivered;
    }), "client receives delayed pre-resync delta");
    check(delayed_delta_status == ReplicationReceiveStatus::PendingOrRejected &&
          receiver.last_applied_sequence() == replacement_sequence &&
          applied_batches == 3 &&
          client_world.at(entity_id.value).state.position.x == 25.0,
          "delayed stale delta is rejected without applying stale world state");

    check(coordinator.snapshot_required(client_id),
          "replacement snapshot remains pending until application ACK");

    check(!coordinator.send_delta(client_id).complete(),
          "server gates deltas while replacement snapshot is unacknowledged");
    const auto replacement_ack = receiver.acknowledgement();
    check(replacement_ack.has_value(), "receiver exposes replacement snapshot ACK");
    const auto replacement_ack_wire = ReplicationControlCodec::encode(*replacement_ack);
    check(client.send(ChannelId::Control, replacement_ack_wire) == SendStatus::Ok,
          "client queues replacement snapshot ACK");
    check(pump_until(server, client, [&] {
        return !coordinator.snapshot_required(client_id) &&
               !coordinator.has_unacknowledged(client_id);
    }), "server resumes replication after replacement snapshot ACK");

    check(registry.update(entity_id, {27, 0, 0}, {3, 0, 0}),
          "server entity updated after resync recovery");
    spatial.upsert(entity_id, {27, 0, 0});
    const auto contiguous_delta = coordinator.send_delta(client_id);
    check(contiguous_delta.complete(),
          "server sends the next contiguous delta after resync snapshot ACK");
    check(pump_until(server, client, [&] {
        consume();
        return applied_batches == 4;
    }), "client applies contiguous delta after rejecting delayed stale delta");
    check(receiver.last_applied_sequence() == replacement_sequence + 1 &&
          client_world.at(entity_id.value).state.position.x == 27.0,
          "post-resync contiguous delta advances baseline and applies current state");
    const auto contiguous_ack = receiver.acknowledgement();
    check(contiguous_ack.has_value(), "receiver exposes ACK for post-resync delta");
    const auto contiguous_ack_wire = ReplicationControlCodec::encode(*contiguous_ack);
    check(client.send(ChannelId::Control, contiguous_ack_wire) == SendStatus::Ok,
          "client queues post-resync contiguous delta ACK");
    check(pump_until(server, client, [&] {
        return coordinator.last_acknowledged(client_id) == receiver.last_applied_sequence();
    }), "server receives post-resync contiguous delta ACK");

    check(registry.update(entity_id, {30, 0, 0}, {4, 0, 0}),
          "server entity updated before ACK-timeout scenario");
    spatial.upsert(entity_id, {30, 0, 0});
    const auto unacknowledged_delta = coordinator.send_delta(client_id);
    check(unacknowledged_delta.complete(), "next delta is sent after replacement snapshot ACK");
    check(pump_until(server, client, [&] {
        consume();
        return applied_batches == 5;
    }), "client applies delta whose application ACK will be withheld");
    const auto timed_out_sequence = receiver.last_applied_sequence();
    const auto recovered = coordinator.poll_timeouts(
        ReplicationSessionCoordinator::Clock::now() + 1s);
    check(recovered == 1, "application ACK timeout triggers automatic snapshot recovery");
    check(pump_until(server, client, [&] {
        consume();
        return applied_batches == 6;
    }), "client applies timeout-triggered replacement snapshot");
    check(receiver.last_applied_sequence() > timed_out_sequence,
          "timeout recovery advances the application sequence");
    check(client_world.at(entity_id.value).state.position.x == 30.0,
          "timeout snapshot contains latest authoritative entity state");
    const auto timeout_ack = receiver.acknowledgement();
    check(timeout_ack.has_value(), "receiver exposes timeout-recovery snapshot ACK");
    const auto timeout_ack_wire = ReplicationControlCodec::encode(*timeout_ack);
    check(client.send(ChannelId::Control, timeout_ack_wire) == SendStatus::Ok,
          "client queues timeout-recovery snapshot ACK");
    check(pump_until(server, client, [&] {
        return !coordinator.snapshot_required(client_id) &&
               !coordinator.has_unacknowledged(client_id);
    }), "timeout-recovery snapshot is acknowledged");

    // Exercise the complete host handoff hook against this live authenticated
    // replication session. The old owner has an outstanding delivery when epoch 2
    // takes over; the coordinator callback must rebind the real session before target
    // activation is allowed.
    const RegionID migrated_region{700};
    check(coordinator.set_client_scope(client_id, migrated_region, 1),
          "bind authenticated replication client to region epoch 1");
    const auto old_owner_snapshot = coordinator.send_snapshot(client_id);
    check(old_owner_snapshot.complete(),
          "old owner sends an epoch-1 snapshot before handoff");
    check(pump_until(server, client, [&] {
        consume();
        return applied_batches == 7;
    }), "client applies old-owner snapshot before authority handoff");
    const auto old_owner_sequence = receiver.last_applied_sequence();
    check(coordinator.snapshot_required(client_id) &&
              coordinator.has_unacknowledged(client_id),
          "epoch-1 snapshot remains unacknowledged at handoff");

    RegionAuthority handoff_authority;
    WorldRegionDirectory handoff_directory;
    RegionMigrationCoordinator migration(handoff_authority, handoff_directory);
    check(handoff_directory.register_server({1}), "register handoff source server");
    check(handoff_directory.register_server({2}), "register handoff target server");
    check(migration.assign_region(migrated_region, {1}), "assign handoff region to source");
    RegionStateTransferLimits handoff_limits;
    handoff_limits.max_chunk_bytes = 128;
    RegionStateSnapshot handoff_snapshot{migrated_region, {1}, 1, 100, {}};
    const auto handoff_package = make_region_state_transfer(handoff_snapshot, {2}, handoff_limits);
    check(handoff_package.has_value(), "build handoff snapshot package");
    if (!handoff_package) return EXIT_FAILURE;
    RegionStateTransferReceiver handoff_receiver({2}, {1}, 1, handoff_limits);
    RegionHandoffCoordinator handoff(migration, handoff_receiver);
    check(handoff.begin(migrated_region, {1}, {2}, 1), "begin integrated region handoff");
    check(handoff.begin_snapshot(handoff_package->manifest), "begin integrated handoff snapshot");
    for (std::size_t i = 0; i < handoff_package->chunks.size(); ++i) {
        const auto status = handoff.accept_snapshot_chunk(i, handoff_package->chunks[i]);
        check(status == RegionTransferChunkStatus::Accepted ||
                  status == RegionTransferChunkStatus::Complete,
              "accept integrated handoff snapshot chunk");
    }
    check(handoff.stage_snapshot([](const RegionStateSnapshot& staged) {
        return staged.region == RegionID{700} && staged.sequence == 100;
    }), "stage integrated handoff snapshot");
    check(handoff.freeze_source([] { return true; }), "freeze integrated handoff source");
    check(handoff.seal_final_delta(100), "seal integrated handoff catch-up stream");

    RegionReplicationInterestRegistry interested_clients;
    check(interested_clients.bind(client_id, migrated_region),
          "register authenticated client interest in handoff region");
    bool first_scope_bind_attempt = true;
    check(!handoff.commit_authority([&](RegionID region, ServerID owner, std::uint64_t epoch) {
        if (region != migrated_region || owner != ServerID{2} || epoch != 2) return false;
        return interested_clients.rebind_region(region, owner, epoch,
            [&](ClientID interested, RegionID scope, ServerID, std::uint64_t) {
                if (!coordinator.set_client_scope(interested, scope, epoch)) return false;
                if (first_scope_bind_attempt) {
                    first_scope_bind_attempt = false;
                    return false; // Simulate a later interested session failing after this one was rebound.
                }
                return true;
            });
    }), "integrated handoff reports partial client scope binding for retry");
    check(!handoff.activate_target([] { return true; }),
          "integrated target activation waits for every client scope binding");
    check(handoff.commit_authority([&](RegionID region, ServerID owner, std::uint64_t epoch) {
        return interested_clients.rebind_region(region, owner, epoch,
            [&](ClientID interested, RegionID scope, ServerID, std::uint64_t) {
                return coordinator.set_client_scope(interested, scope, epoch);
            });
    }), "integrated handoff retries idempotent replication scope binding");
    check(handoff.activate_target([] { return true; }),
          "integrated target activates after replication session rebinding");
    const auto successor_snapshot = coordinator.send_snapshot(client_id);
    check(successor_snapshot.complete(),
          "successor sends a fresh snapshot after coordinator scope transition");
    check(pump_until(server, client, [&] {
        consume();
        return applied_batches == 8;
    }), "client applies successor snapshot for epoch 2");
    const auto successor_sequence = receiver.last_applied_sequence();
    check(successor_sequence > old_owner_sequence,
          "successor snapshot uses a newer server replication sequence");

    const auto delayed_old_ack = ReplicationControlCodec::encode({
        ReplicationControlKind::Acknowledgement, old_owner_sequence,
        migrated_region, 1});
    check(client.send(ChannelId::Control, delayed_old_ack) == SendStatus::Ok,
          "client queues delayed epoch-1 application ACK after handoff");
    check(pump_until(server, client, [&] {
        return last_control_status == ReplicationControlStatus::Rejected;
    }), "session coordinator rejects delayed ACK from former owner epoch");
    check(coordinator.snapshot_required(client_id) &&
              coordinator.has_unacknowledged(client_id) &&
              coordinator.last_acknowledged(client_id) == 0,
          "stale epoch-1 ACK cannot acknowledge the epoch-2 successor snapshot");
    check(!coordinator.send_delta(client_id).complete(),
          "successor deltas remain blocked while epoch-2 snapshot is unacknowledged");

    const auto current_epoch_ack = ReplicationControlCodec::encode({
        ReplicationControlKind::Acknowledgement, successor_sequence,
        migrated_region, 2});
    check(client.send(ChannelId::Control, current_epoch_ack) == SendStatus::Ok,
          "client queues current epoch-2 successor snapshot ACK");
    check(pump_until(server, client, [&] {
        return last_control_status == ReplicationControlStatus::Acknowledged &&
               !coordinator.snapshot_required(client_id) &&
               !coordinator.has_unacknowledged(client_id);
    }), "only current epoch-2 ACK releases successor replication");

    check(registry.update(entity_id, {35, 0, 0}, {5, 0, 0}),
          "server entity updated after successful epoch-2 acknowledgement");
    spatial.upsert(entity_id, {35, 0, 0});
    const auto successor_delta = coordinator.send_delta(client_id);
    check(successor_delta.complete(),
          "successor can publish the next delta after current-epoch ACK");
    check(pump_until(server, client, [&] {
        consume();
        return applied_batches == 9;
    }), "client applies contiguous successor delta after handoff");
    check(receiver.last_applied_sequence() == successor_sequence + 1 &&
              client_world.at(entity_id.value).state.position.x == 35.0,
          "successor delta advances state only after epoch-2 snapshot ACK");

    client.disconnect();
    pump_until(server, client, [&] { return client.state() == ClientState::Closed; }, 2000ms);

    if (failures == 0) std::cout << "DWE replication transport integration passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
