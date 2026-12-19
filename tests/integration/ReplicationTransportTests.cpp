#include "dwe/network/ClientConnection.h"
#include "dwe/network/Server.h"
#include "dwe/network/UdpTransport.h"
#include "dwe/world/ReplicationClientReceiver.h"
#include "dwe/world/ReplicationServerBridge.h"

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
    check(manager.add_client(client_id, {0, 0, 0}, 500), "replication client registered");
    ReplicationAckTracker ack_tracker;
    check(ack_tracker.add_client(client_id), "application ACK tracker client registered");
    server.set_message_handler([&](Server&, const ChannelMessage& message) {
        process_replication_control(ack_tracker, client_id, message);
    });

    EntityRegistry registry;
    SpatialHashGrid spatial;
    const auto entity_id = registry.create(EntityType::Actor, {1}, {1}, {10, 0, 0});
    spatial.upsert(entity_id, {10, 0, 0});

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

    auto snapshot = manager.build(client_id, registry, spatial);
    const auto snapshot_send = send_replication_batch(server, manager, client_id,
                                                       client.session_id(), snapshot);
    check(snapshot_send.complete(), "all snapshot chunks accepted and manager committed");
    check(pump_until(server, client, [&] {
        consume();
        return applied_batches == 1;
    }), "complete snapshot delivered over authenticated reliable WorldSync");
    check(client_world.size() == 1 && client_world.contains(entity_id.value),
          "client world contains snapshot entity");
    check(receiver.last_applied_sequence() == snapshot.sequence,
          "client receiver commits snapshot sequence");
    const auto snapshot_ack = receiver.acknowledgement();
    check(snapshot_ack.has_value(), "receiver exposes application ACK after snapshot apply");
    const auto snapshot_ack_wire = ReplicationControlCodec::encode(*snapshot_ack);
    check(client.send(ChannelId::Control, snapshot_ack_wire) == SendStatus::Ok,
          "client queues snapshot application ACK on Control");
    check(pump_until(server, client, [&] {
        return ack_tracker.last_acknowledged(client_id) == snapshot.sequence;
    }), "server receives application ACK for applied snapshot");

    check(registry.update(entity_id, {25, 0, 0}, {2, 0, 0}), "server entity updated");
    spatial.upsert(entity_id, {25, 0, 0});
    auto delta = manager.build(client_id, registry, spatial);
    check(delta.kind == ReplicationKind::Delta, "second batch is a delta");
    const auto delta_send = send_replication_batch(server, manager, client_id,
                                                    client.session_id(), delta);
    check(delta_send.complete(), "delta chunks accepted and manager committed");
    check(pump_until(server, client, [&] {
        consume();
        return applied_batches == 2;
    }), "delta delivered over reliable WorldSync");
    check(client_world.contains(entity_id.value) &&
          client_world.at(entity_id.value).state.position.x == 25.0,
          "client applies updated entity state");
    check(receiver.last_applied_sequence() == delta.sequence,
          "client receiver advances after delta");
    const auto delta_ack = receiver.acknowledgement();
    check(delta_ack.has_value(), "receiver exposes application ACK after delta apply");
    const auto delta_ack_wire = ReplicationControlCodec::encode(*delta_ack);
    check(client.send(ChannelId::Control, delta_ack_wire) == SendStatus::Ok,
          "client queues delta application ACK on Control");
    check(pump_until(server, client, [&] {
        return ack_tracker.last_acknowledged(client_id) == delta.sequence;
    }), "server receives application ACK for applied delta");

    const auto resync_wire = ReplicationControlCodec::encode(
        {ReplicationControlKind::ResyncRequest, delta.sequence + 1});
    check(client.send(ChannelId::Control, resync_wire) == SendStatus::Ok,
          "client queues sequence-gap resync request on Control");
    check(pump_until(server, client, [&] {
        return ack_tracker.snapshot_required(client_id);
    }), "server marks client snapshot-required after resync request");

    client.disconnect();
    pump_until(server, client, [&] { return client.state() == ClientState::Closed; }, 2000ms);

    if (failures == 0) std::cout << "DWE replication transport integration passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
