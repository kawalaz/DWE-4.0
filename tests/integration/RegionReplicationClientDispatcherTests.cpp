#include "dwe/network/ClientConnection.h"
#include "dwe/network/Server.h"
#include "dwe/network/UdpTransport.h"
#include "dwe/world/RegionReplicationClientDispatcher.h"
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

std::vector<std::uint8_t> make_envelope(RegionID region, std::uint64_t epoch,
                                        ReplicationKind kind, std::uint64_t sequence) {
    ReplicationBatch batch;
    batch.kind = kind;
    batch.sequence = sequence;
    if (kind == ReplicationKind::Snapshot) {
        ReplicatedEntity entity;
        entity.id = EntityID{501};
        entity.type = EntityType::Actor;
        entity.state.position = {5.0, 0.0, 9.0};
        entity.state.revision = 1;
        batch.entities.push_back(entity);
    }
    const auto chunks = BinaryReplicationCodec::encode(
        batch, kMaxChannelDataSize - kRegionReplicationEnvelopeHeaderSize);
    if (chunks.size() != 1) return {};
    std::vector<std::uint8_t> wire;
    if (!RegionReplicationEnvelopeCodec::encode(region, epoch, chunks.front(), wire))
        return {};
    return wire;
}
}

int main() {
    ServerConfig server_config;
    server_config.port = 0;
    server_config.receive_timeout_ms = 0;
    server_config.echo = false;
    server_config.connection.rate = RateLimitConfig::unlimited();
    Server server(std::make_unique<UdpTransport>(), server_config);
    std::string error;
    check(server.start(&error), "loopback server starts");

    UdpTransport transport;
    check(transport.open(0, &error), "client transport opens");
    ClientConfig config;
    config.host = "127.0.0.1";
    config.port = server.port();
    ClientConnection client(transport, config);
    client.connect();

    const auto pump = [&](const std::function<bool()>& done,
                          std::chrono::milliseconds timeout = 3000ms) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            server.poll();
            client.update();
            if (done()) return true;
            std::this_thread::sleep_for(1ms);
        }
        return done();
    };
    check(pump([&] { return client.connected(); }),
          "client completes authenticated handshake");
    if (!client.connected()) return EXIT_FAILURE;

    constexpr RegionID region{71};
    constexpr std::uint64_t epoch = 12;
    RegionReplicationClientDispatcher dispatcher(client, region, epoch);

    std::vector<ReplicationControlMessage> received_controls;
    server.set_message_handler([&](Server&, const ChannelMessage& message) {
        if (message.channel != ChannelId::Control) return;
        ReplicationControlMessage decoded;
        if (ReplicationControlCodec::decode(message.data, decoded))
            received_controls.push_back(decoded);
    });

    std::size_t applied = 0;
    const auto apply = [&](const ReplicationBatch& batch) {
        if (batch.kind != ReplicationKind::Snapshot || batch.entities.size() != 1)
            return false;
        ++applied;
        return true;
    };

    const auto snapshot = make_envelope(region, epoch, ReplicationKind::Snapshot, 1);
    check(server.send(client.session_id(), ChannelId::WorldSync, snapshot) == SendStatus::Ok,
          "server queues valid region snapshot");
    RegionReplicationDispatchResult dispatch_result;
    check(pump([&] {
        dispatch_result = dispatcher.dispatch(apply);
        return dispatch_result.applied_batches == 1;
    }), "dispatcher drains and applies complete region snapshot");
    check(applied == 1 && dispatcher.initialized() &&
              dispatcher.last_applied_sequence() == 1,
          "dispatcher commits the applied snapshot sequence");
    check(dispatch_result.control_messages_queued == 1,
          "dispatcher queues application ACK on Control");

    check(pump([&] {
        return !received_controls.empty();
    }), "server receives application ACK from dispatcher");
    check(received_controls.size() == 1 &&
              received_controls.front().kind == ReplicationControlKind::Acknowledgement &&
              received_controls.front().sequence == 1,
          "dispatcher ACK identifies the applied sequence");

    const auto gap = make_envelope(region, epoch, ReplicationKind::Delta, 3);
    check(server.send(client.session_id(), ChannelId::WorldSync, gap) == SendStatus::Ok,
          "server queues a delta before the initial snapshot sequence exists for it");
    check(pump([&] {
        dispatch_result = dispatcher.dispatch(apply);
        return dispatch_result.control_messages_queued != 0;
    }), "dispatcher emits resync request when a delta arrives before initialization");
    check(pump([&] { return received_controls.size() >= 2; }),
          "server receives dispatcher resync request");
    check(received_controls.back().kind == ReplicationControlKind::ResyncRequest &&
              received_controls.back().sequence == 1,
          "resync request asks for the first missing snapshot sequence");

    const auto wrong_region = make_envelope(RegionID{72}, epoch,
                                            ReplicationKind::Snapshot, 2);
    check(server.send(client.session_id(), ChannelId::WorldSync, wrong_region) == SendStatus::Ok,
          "server queues wrong-region envelope");
    check(pump([&] {
        dispatch_result = dispatcher.dispatch(apply);
        return dispatch_result.rejected_envelopes == 1;
    }), "dispatcher rejects envelope for a different region");
    check(applied == 1, "wrong-region envelope never reaches application callback");

    check(dispatcher.update_authority(region, epoch + 1),
          "dispatcher accepts trusted authority epoch update");
    check(dispatcher.last_applied_sequence() == 0 && !dispatcher.initialized(),
          "authority update resets receiver sequence state");

    client.disconnect();
    pump([&] { return client.state() == ClientState::Closed; }, 1500ms);
    server.shutdown();

    if (failures == 0)
        std::cout << "DWE region replication client dispatcher integration passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
