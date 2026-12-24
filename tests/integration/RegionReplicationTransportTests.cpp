#include "dwe/network/ClientConnection.h"
#include "dwe/network/Server.h"
#include "dwe/network/UdpTransport.h"
#include "dwe/world/RegionReplicationClientReceiver.h"
#include "dwe/world/ReplicationWire.h"

#include <chrono>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <thread>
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
                std::chrono::milliseconds timeout = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        server.poll();
        client.update();
        if (done()) return true;
        std::this_thread::sleep_for(1ms);
    }
    return done();
}

std::vector<std::uint8_t> make_envelope(RegionID region, std::uint64_t epoch,
                                        std::uint64_t sequence, EntityID entity) {
    ReplicationBatch batch;
    batch.kind = ReplicationKind::Snapshot;
    batch.sequence = sequence;
    ReplicatedEntity replicated;
    replicated.id = entity;
    replicated.type = EntityType::Actor;
    replicated.state.position = {12.5, 0.0, -4.0};
    replicated.state.revision = 1;
    batch.entities.push_back(replicated);

    const auto chunks = BinaryReplicationCodec::encode(
        batch, kMaxChannelDataSize - kRegionReplicationEnvelopeHeaderSize);
    if (chunks.size() != 1) return {};
    std::vector<std::uint8_t> envelope;
    if (!RegionReplicationEnvelopeCodec::encode(region, epoch, chunks.front(), envelope))
        return {};
    return envelope;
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
    check(server.start(&error), "loopback server starts");

    UdpTransport client_transport;
    check(client_transport.open(0, &error), "client UDP transport opens");
    ClientConfig client_config;
    client_config.host = "127.0.0.1";
    client_config.port = server.port();
    ClientConnection client(client_transport, client_config);
    client.connect();
    check(pump_until(server, client, [&] { return client.connected(); }),
          "client completes authenticated DWEP handshake");
    if (!client.connected()) return EXIT_FAILURE;

    constexpr RegionID region{41};
    constexpr RegionID other_region{42};
    constexpr std::uint64_t initial_epoch = 7;
    RegionReplicationClientReceiver receiver(client.session_id(), region, initial_epoch);
    std::size_t applied = 0;
    std::uint64_t last_entity = 0;
    const auto apply = [&](const ReplicationBatch& batch) {
        if (batch.kind != ReplicationKind::Snapshot || batch.entities.size() != 1)
            return false;
        ++applied;
        last_entity = batch.entities.front().id.value;
        return true;
    };

    auto send_and_consume = [&](const std::vector<std::uint8_t>& envelope,
                                RegionReplicationReceiveStatus& received) {
        if (envelope.empty() ||
            server.send(client.session_id(), ChannelId::WorldSync, envelope) != SendStatus::Ok)
            return false;
        return pump_until(server, client, [&] {
            std::vector<ChannelMessage> delivered;
            client.drain_delivered(delivered);
            for (const auto& message : delivered) {
                if (message.channel == ChannelId::WorldSync)
                    received = receiver.accept(message, apply);
            }
            return received != RegionReplicationReceiveStatus::PendingOrRejected;
        });
    };

    RegionReplicationReceiveStatus status = RegionReplicationReceiveStatus::PendingOrRejected;
    check(send_and_consume(make_envelope(region, initial_epoch - 1, 1, EntityID{100}), status) &&
              status == RegionReplicationReceiveStatus::RejectedRegionOrEpoch,
          "stale ownership epoch is rejected before DWRP reaches the assembler");
    check(applied == 0, "stale owner data never reaches the apply callback");

    check(send_and_consume(make_envelope(other_region, initial_epoch, 1, EntityID{101}), status) &&
              status == RegionReplicationReceiveStatus::RejectedRegionOrEpoch,
          "replication envelope for another region is rejected");

    check(send_and_consume(make_envelope(region, initial_epoch, 1, EntityID{102}), status) &&
              status == RegionReplicationReceiveStatus::Applied,
          "valid region and epoch snapshot applies over authenticated WorldSync");
    check(applied == 1 && last_entity == 102,
          "only the authorized snapshot changes client state");
    const auto first_ack = receiver.acknowledgement();
    check(first_ack && first_ack->sequence == 1,
          "application ACK is exposed only after atomic snapshot apply");

    check(!receiver.update_authority(region, initial_epoch - 1),
          "receiver rejects a stale authority epoch without rolling back its fence");
    check(receiver.ownership_epoch() == initial_epoch && receiver.initialized() &&
              receiver.last_applied_sequence() == 1,
          "rejected stale authority update preserves the current receiver state");

    check(!receiver.update_authority(other_region, initial_epoch + 1),
          "single-region receiver rejects authority updates for a different region");
    check(receiver.region() == region && receiver.ownership_epoch() == initial_epoch &&
              receiver.initialized() && receiver.last_applied_sequence() == 1,
          "rejected cross-region authority update preserves region and replication state");
    check(receiver.update_authority(region, initial_epoch + 1),
          "host can advance the receiver to the newly authorized ownership epoch");
    check(receiver.last_applied_sequence() == 0 && !receiver.initialized(),
          "authority change resets sequence baseline and initialization state");
    check(send_and_consume(make_envelope(region, initial_epoch, 1, EntityID{103}), status) &&
              status == RegionReplicationReceiveStatus::RejectedRegionOrEpoch,
          "packets from the previous owner remain rejected after authority update");
    check(applied == 1, "old epoch packet cannot mutate the client world after handoff");

    check(send_and_consume(make_envelope(region, initial_epoch + 1, 1, EntityID{104}), status) &&
              status == RegionReplicationReceiveStatus::Applied,
          "new owner snapshot initializes replication at the new epoch");
    check(applied == 2 && last_entity == 104 && receiver.last_applied_sequence() == 1,
          "new epoch starts from a clean sequence baseline");

    client.disconnect();
    pump_until(server, client, [&] { return client.state() == ClientState::Closed; }, 1500ms);
    server.shutdown();

    if (failures == 0)
        std::cout << "DWE region replication transport integration passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
