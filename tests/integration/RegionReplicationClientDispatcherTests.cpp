#include "dwe/network/ClientConnection.h"
#include "dwe/network/Server.h"
#include "dwe/network/UdpTransport.h"
#include "dwe/world/RegionReplicationClientDispatcher.h"
#include "dwe/world/RegionAuthorityUpdate.h"
#include "dwe/world/ReplicationWire.h"
#include "dwe/world/RegionReplicationServerBridge.h"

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

void test_region_authority_update_codec() {
    const RegionAuthorityUpdate expected{
        RegionID{0x0102030405060708ULL}, 0x1112131415161718ULL};
    std::vector<std::uint8_t> wire;
    check(RegionAuthorityUpdateCodec::encode(expected, wire),
          "DWLU encoder accepts a nonzero region and epoch");
    check(wire.size() == kRegionAuthorityUpdateWireSize &&
              RegionAuthorityUpdateCodec::has_magic(wire),
          "DWLU encoding has the exact wire size and recognized magic");

    RegionAuthorityUpdate decoded{RegionID{99}, 99};
    check(RegionAuthorityUpdateCodec::decode(wire, decoded) &&
              decoded.region == expected.region &&
              decoded.ownership_epoch == expected.ownership_epoch,
          "DWLU round trip preserves region and ownership epoch");

    const auto rejects_without_mutation = [&](std::vector<std::uint8_t> malformed,
                                               const char* message) {
        RegionAuthorityUpdate output{RegionID{77}, 88};
        const bool accepted = RegionAuthorityUpdateCodec::decode(malformed, output);
        check(!accepted, message);
        check(output.region == RegionID{77} && output.ownership_epoch == 88,
              "failed DWLU decode preserves caller-owned output");
    };

    auto malformed = wire;
    malformed[0] ^= 0x01;
    check(!RegionAuthorityUpdateCodec::has_magic(malformed),
          "DWLU magic probe rejects a different signature");
    rejects_without_mutation(malformed, "DWLU decoder rejects a different signature");

    malformed = wire;
    malformed[4] = static_cast<std::uint8_t>(kRegionAuthorityUpdateVersion + 1);
    rejects_without_mutation(malformed, "DWLU decoder rejects an unsupported version");

    malformed = wire;
    for (std::size_t i = 5; i < 13; ++i) malformed[i] = 0;
    rejects_without_mutation(malformed, "DWLU decoder rejects a zero region");

    malformed = wire;
    for (std::size_t i = 13; i < 21; ++i) malformed[i] = 0;
    rejects_without_mutation(malformed, "DWLU decoder rejects a zero ownership epoch");

    malformed = wire;
    malformed.pop_back();
    rejects_without_mutation(malformed, "DWLU decoder rejects a truncated message");

    malformed = wire;
    malformed.push_back(0);
    rejects_without_mutation(malformed, "DWLU decoder rejects trailing bytes");

    check(!RegionAuthorityUpdateCodec::has_magic(
              std::span<const std::uint8_t>(wire.data(), 3)),
          "DWLU magic probe rejects an incomplete signature");
}

}

int main() {
    test_region_authority_update_codec();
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
    constexpr std::uint64_t epoch = 1;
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
              received_controls.front().sequence == 1 &&
              received_controls.front().region == region &&
              received_controls.front().ownership_epoch == epoch,
          "dispatcher ACK identifies the applied sequence and authority epoch");

    const auto gap = make_envelope(region, epoch, ReplicationKind::Delta, 3);
    check(server.send(client.session_id(), ChannelId::WorldSync, gap) == SendStatus::Ok,
          "server queues a delta with a gap after the applied snapshot");
    check(pump([&] {
        dispatch_result = dispatcher.dispatch(apply);
        return dispatch_result.control_messages_queued != 0;
    }), "dispatcher emits resync request when a delta arrives before initialization");
    check(pump([&] { return received_controls.size() >= 2; }),
          "server receives dispatcher resync request");
    check(received_controls.back().kind == ReplicationControlKind::ResyncRequest &&
              received_controls.back().sequence == 2 &&
              received_controls.back().region == region &&
              received_controls.back().ownership_epoch == epoch,
          "resync request identifies the missing sequence and authority epoch");

    const auto wrong_region = make_envelope(RegionID{72}, epoch,
                                            ReplicationKind::Snapshot, 2);
    check(server.send(client.session_id(), ChannelId::WorldSync, wrong_region) == SendStatus::Ok,
          "server queues wrong-region envelope");
    check(pump([&] {
        dispatch_result = dispatcher.dispatch(apply);
        return dispatch_result.rejected_envelopes == 1;
    }), "dispatcher rejects envelope for a different region");
    check(applied == 1, "wrong-region envelope never reaches application callback");

    // Exercise the server publication gate and the same bounded outbox used for
    // successor snapshots, then deliver those packets through the real loopback UDP
    // session consumed by RegionReplicationClientDispatcher.
    RegionAuthority authority;
    WorldRegionDirectory directory;
    RegionMigrationCoordinator migration(authority, directory);
    check(directory.register_server({91}), "register old region owner");
    check(directory.register_server({92}), "register successor region owner");
    check(migration.assign_region(region, {91}), "assign initial region authority");
    RegionRoutingBootstrap bootstrap(migration);
    bootstrap.start();
    check(bootstrap.advance().ready(), "region routing bootstrap is ready");
    RegionRoutingAdmissionGate gate(bootstrap, migration);

    check(migration.begin_migration(region, {91}, {92}, epoch),
          "begin authority transfer after initial snapshot");
    check(migration.commit_migration(region, {91}, {92}, epoch),
          "commit new region owner before publishing DWLU");

    ReplicationOutbox outbox;
    check(outbox.configure({1}, 1024 * 1024, 1024 * 1024),
          "configure bounded server replication outbox");
    check(queue_region_authority_update(
              gate, region, {92}, epoch + 1, outbox, {1},
              ReplicationPriority::Normal) == SendStatus::Ok,
          "successor queues DWLU after committed authority transfer");

    EntityRegistry region_entities;
    const auto successor_entity = region_entities.create(
        EntityType::Actor, {1}, region, {15.0, 0.0, 3.0});
    SpatialHashGrid region_spatial(10.0);
    region_spatial.upsert(successor_entity, {15.0, 0.0, 3.0});
    check(region_spatial.query({0, 0, 0}, 100.0).size() == 1,
          "index successor-owned entity for initial snapshot");
    ReplicationManager successor_replication;
    check(successor_replication.add_client({1}, {0, 0, 0}, 100),
          "configure successor region replication client");
    check(successor_replication.force_snapshot({1}),
          "handoff requires a fresh successor snapshot");
    const auto successor = queue_region_replication_batch(
        gate, region, {92}, epoch + 1, successor_replication, {1},
        region_entities, region_spatial, outbox, ReplicationPriority::Normal);
    check(successor.complete() && successor.batch.kind == ReplicationKind::Snapshot,
          "successor queues its first snapshot behind DWLU");

    const auto ordered_packets = outbox.drain({1});
    check(ordered_packets.size() == 2,
          "server outbox contains DWLU followed by successor snapshot");
    if (ordered_packets.size() == 2) {
        // Model a transport interruption after the authority fence was accepted but
        // before the successor snapshot. The outbox must retain the unsent head packet.
        ReplicationOutbox interrupted_outbox;
        check(interrupted_outbox.configure({2}, 1024 * 1024, 1024 * 1024),
              "configure outbox for interrupted handoff delivery");
        check(interrupted_outbox.enqueue_batch(
                  {2}, ReplicationPriority::Normal, ordered_packets),
              "queue authority fence and successor snapshot for interrupted delivery");
        std::vector<std::vector<std::uint8_t>> accepted_before_failure;
        const auto first_dispatch = interrupted_outbox.dispatch(
            {2}, [&](std::span<const std::uint8_t> packet) {
                if (!accepted_before_failure.empty()) return false;
                accepted_before_failure.emplace_back(packet.begin(), packet.end());
                return true;
            });
        check(first_dispatch == 1 && accepted_before_failure.size() == 1,
              "transport interruption occurs after authority fence acceptance");
        check(accepted_before_failure.front() == ordered_packets[0] &&
                  interrupted_outbox.queued({2}) == 1,
              "successor snapshot remains queued after partial handoff delivery");
        std::vector<std::vector<std::uint8_t>> recovered_after_failure;
        const auto retry_dispatch = interrupted_outbox.dispatch(
            {2}, [&](std::span<const std::uint8_t> packet) {
                recovered_after_failure.emplace_back(packet.begin(), packet.end());
                return true;
            });
        check(retry_dispatch == 1 && recovered_after_failure.size() == 1 &&
                  recovered_after_failure.front() == ordered_packets[1] &&
                  interrupted_outbox.queued({2}) == 0,
              "outbox retries the exact successor snapshot after transport recovery");
        check(interrupted_outbox.enqueue_batch(
                  {2}, ReplicationPriority::Normal, ordered_packets),
              "requeue handoff packets for disconnect-before-delivery scenario");
        const auto rejected_before_delivery = interrupted_outbox.dispatch(
            {2}, [](std::span<const std::uint8_t>) { return false; });
        check(rejected_before_delivery == 0 &&
                  interrupted_outbox.queued({2}) == 2,
              "disconnect before DWLU delivery retains the complete old-session batch");
        check(interrupted_outbox.remove_client({2}) &&
                  interrupted_outbox.queued({2}) == 0,
              "retiring the disconnected session discards its stale outbox");
        ReplicationOutbox replacement_outbox;
        check(replacement_outbox.configure({3}, 1024 * 1024, 1024 * 1024),
              "configure replacement session outbox after missed authority update");
        check(replacement_outbox.enqueue({3}, ReplicationPriority::Critical,
                                         ordered_packets[1]),
              "replacement session queues only trusted current-epoch bootstrap snapshot");
        const auto replacement_packets = replacement_outbox.drain({3});
        check(replacement_packets.size() == 1 &&
                  replacement_packets.front() == ordered_packets[1],
              "replacement session does not replay the missed DWLU or stale old-session queue");
    }
    if (ordered_packets.size() == 2) {
        RegionAuthorityUpdate queued_update;
        check(RegionAuthorityUpdateCodec::decode(ordered_packets[0], queued_update) &&
                  queued_update.region == region &&
                  queued_update.ownership_epoch == epoch + 1,
              "first outbox packet is the committed authority update");
        RegionReplicationEnvelopeView queued_snapshot;
        check(RegionReplicationEnvelopeCodec::decode_for_epoch(
                  ordered_packets[1], region, epoch + 1, queued_snapshot),
              "second outbox packet is fenced to the successor epoch");
        check(server.send(client.session_id(), ChannelId::WorldSync,
                          ordered_packets[0]) == SendStatus::Ok,
              "loopback server queues DWLU on reliable-ordered WorldSync");
        check(server.send(client.session_id(), ChannelId::WorldSync,
                          make_envelope(region, epoch, ReplicationKind::Snapshot, 2)) ==
                  SendStatus::Ok,
              "old owner's queued snapshot is placed after DWLU for stale rejection");
        check(server.send(client.session_id(), ChannelId::WorldSync,
                          ordered_packets[1]) == SendStatus::Ok,
              "loopback server queues successor snapshot after the stale packet");
    } else {
        check(false, "cannot exercise loopback handoff without both ordered outbox packets");
    }
    check(pump([&] {
        dispatch_result = dispatcher.dispatch(apply);
        return dispatcher.initialized() && dispatcher.ownership_epoch() == epoch + 1;
    }), "dispatcher applies ordered authority update and new-owner snapshot");
    check(dispatch_result.authority_updates_applied == 1 &&
              dispatch_result.rejected_envelopes == 1,
          "dispatcher applies the epoch update before rejecting the stale snapshot");
    check(dispatcher.last_applied_sequence() == 1 && applied == 2,
          "new epoch starts from a fresh snapshot sequence baseline");

    check(!dispatcher.update_authority(region, epoch),
          "dispatcher rejects a stale out-of-band authority update");

    // A disconnected session is terminal. Reconnect with a fresh authenticated
    // session and reconstruct the dispatcher from trusted current routing state.
    client.disconnect();
    check(pump([&] { return client.state() == ClientState::Closed; }, 1500ms),
          "old client session closes before reconnect");

    UdpTransport reconnect_transport;
    check(reconnect_transport.open(0, &error), "reconnect transport opens");
    ClientConnection reconnect_client(reconnect_transport, config);
    reconnect_client.connect();
    const auto reconnect_pump = [&](const std::function<bool()>& done,
                                    std::chrono::milliseconds timeout = 3000ms) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            server.poll();
            reconnect_client.update();
            if (done()) return true;
            std::this_thread::sleep_for(1ms);
        }
        return done();
    };
    check(reconnect_pump([&] { return reconnect_client.connected(); }),
          "new client session completes authenticated handshake");

    if (reconnect_client.connected()) {
        RegionReplicationClientDispatcher reconnected_dispatcher(
            reconnect_client, region, epoch + 1);
        const auto bootstrap_snapshot = make_envelope(
            region, epoch + 1, ReplicationKind::Snapshot, 1);
        check(server.send(reconnect_client.session_id(), ChannelId::WorldSync,
                          bootstrap_snapshot) == SendStatus::Ok,
              "server sends trusted epoch-2 bootstrap snapshot to reconnecting client");
        RegionReplicationDispatchResult reconnect_result;
        check(reconnect_pump([&] {
            reconnect_result = reconnected_dispatcher.dispatch(apply);
            return reconnect_result.applied_batches == 1;
        }), "new dispatcher applies fresh snapshot after reconnect");
        check(reconnected_dispatcher.initialized() &&
                  reconnected_dispatcher.ownership_epoch() == epoch + 1 &&
                  reconnected_dispatcher.last_applied_sequence() == 1 &&
                  applied == 3,
              "reconnect bootstrap restores current epoch with a fresh sequence baseline");
        check(reconnect_pump([&] { return received_controls.size() >= 3; }),
              "server receives application ACK for reconnect bootstrap snapshot");
        check(received_controls.back().kind == ReplicationControlKind::Acknowledgement &&
                  received_controls.back().sequence == 1 &&
                  received_controls.back().region == region &&
                  received_controls.back().ownership_epoch == epoch + 1,
              "reconnected session ACKs its bootstrap snapshot in the current epoch");
        reconnect_client.disconnect();
        reconnect_pump([&] { return reconnect_client.state() == ClientState::Closed; }, 1500ms);
    } else {
        check(false, "cannot verify reconnect bootstrap without an authenticated session");
    }

    server.shutdown();

    if (failures == 0)
        std::cout << "DWE region replication client dispatcher integration passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
