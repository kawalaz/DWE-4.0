#include "dwe/world/RegionHandoffControlPlaneDispatcher.h"
#include "dwe/world/RegionHandoffReplicationCodec.h"

#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <vector>

using namespace dwe::world;

class TestIdentitySource final : public IAuthenticatedServerTransport {
public:
    std::optional<AuthenticatedServerPeer> authenticated_peer(dwe::core::SessionId session) const override {
        const auto it = peers.find(session);
        return it == peers.end() ? std::nullopt : std::optional<AuthenticatedServerPeer>(it->second);
    }
    std::map<dwe::core::SessionId, AuthenticatedServerPeer> peers;
};

static void put_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(value >> shift));
}
static void put_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(value >> shift));
}
static ServerControlFrame frame_for(RegionHandoffWireMessage message) {
    auto bytes = RegionHandoffWireCodec::encode(message);
    return {ServerControlFrameKind::Handoff,
            bytes ? std::move(*bytes) : std::vector<std::uint8_t>{}};
}
static RegionHandoffWireMessage manifest(std::uint64_t transfer, std::uint32_t payload_bytes) {
    RegionHandoffWireMessage message;
    message.kind = RegionHandoffMessageKind::Manifest;
    message.transfer_id = transfer;
    message.sender = {10};
    message.target = {20};
    message.region = {7};
    message.source_epoch = 3;
    message.message_sequence = 1;
    put_u64(message.payload, 12);       // snapshot sequence
    put_u64(message.payload, 0x1234);   // checksum (verified by receiver after reassembly)
    put_u32(message.payload, 2);        // entity count
    put_u32(message.payload, payload_bytes);
    put_u32(message.payload, 1);        // one chunk under default 1024-byte chunk limit
    return message;
}

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    // Final-delta payload codec round-trips bounded replication changes.
    ReplicationBatch source_delta;
    source_delta.kind = ReplicationKind::Delta;
    source_delta.sequence = 14;
    ReplicatedEntity changed;
    changed.id = {501};
    changed.type = EntityType::Vehicle;
    changed.state.revision = 9;
    changed.state.position = {1.5, -2.0, 3.25};
    changed.state.velocity = {0.5, 0.0, -0.5};
    source_delta.entities.push_back(changed);
    source_delta.despawns.push_back({502});
    auto delta_bytes = RegionHandoffReplicationCodec::encode_delta(source_delta);
    auto final_delta_payload =
        RegionHandoffReplicationCodec::encode_final_delta_payload(source_delta);
    check(delta_bytes.has_value(), "encode bounded replication delta");
    check(final_delta_payload.has_value(), "encode DWHT final-delta payload with sequence prefix");
    ReplicationBatch decoded_delta;
    check(delta_bytes && RegionHandoffReplicationCodec::decode_delta(
              *delta_bytes, source_delta.sequence, decoded_delta),
          "decode bounded replication delta");
    check(decoded_delta.kind == ReplicationKind::Delta && decoded_delta.sequence == 14 &&
          decoded_delta.entities.size() == 1 && decoded_delta.entities[0].id == EntityID{501} &&
          decoded_delta.entities[0].state.position.y == -2.0 &&
          decoded_delta.despawns.size() == 1 && decoded_delta.despawns[0] == EntityID{502},
          "replication delta round-trip preserves updates and despawns");
    ReplicationBatch decoded_final_payload;
    check(final_delta_payload && RegionHandoffReplicationCodec::decode_final_delta_payload(
              *final_delta_payload, decoded_final_payload) &&
          decoded_final_payload.sequence == source_delta.sequence &&
          decoded_final_payload.entities.size() == 1,
          "decode final-delta wire payload including outer sequence");
    auto duplicate_delta = source_delta;
    duplicate_delta.despawns.push_back({501});
    check(!RegionHandoffReplicationCodec::encode_delta(duplicate_delta),
          "reject entity update and despawn collision");
    if (delta_bytes) {
        auto malformed_delta = *delta_bytes;
        malformed_delta.push_back(0);
        check(!RegionHandoffReplicationCodec::decode_delta(
                  malformed_delta, source_delta.sequence, decoded_delta),
              "reject trailing bytes in replication delta");
    }
    ReplicationBatch oversized_delta;
    oversized_delta.kind = ReplicationKind::Delta;
    oversized_delta.sequence = 15;
    for (std::uint64_t id = 600; id < 620; ++id) {
        ReplicatedEntity entity;
        entity.id = {id};
        entity.type = EntityType::Actor;
        entity.state.revision = 1;
        oversized_delta.entities.push_back(entity);
    }
    check(RegionHandoffReplicationCodec::encode_delta(oversized_delta).has_value(),
          "encode a valid delta larger than one DWHT frame");
    check(!RegionHandoffReplicationCodec::encode_final_delta_payload(oversized_delta),
          "reject final-delta payload that cannot fit one DWHT frame");


    // Large final deltas are split into bounded DWHT fragments and reassembled
    // out of order under global/per-peer memory quotas.
    auto delta_chunks = RegionHandoffFinalDeltaChunkCodec::encode(oversized_delta);
    check(delta_chunks && delta_chunks->size() == 2,
          "fragment a delta that exceeds the single-frame budget");
    RegionHandoffFinalDeltaAssembler assembler;
    RegionHandoffFinalDeltaAssemblyResult assembled;
    if (delta_chunks && delta_chunks->size() == 2) {
        RegionHandoffWireMessage fragment;
        fragment.kind = RegionHandoffMessageKind::FinalDeltaChunk;
        fragment.transfer_id = 901;
        fragment.sender = {10};
        fragment.target = {20};
        fragment.region = {7};
        fragment.source_epoch = 3;
        fragment.message_sequence = 1;
        fragment.payload = (*delta_chunks)[1];
        auto encoded_fragment = RegionHandoffWireCodec::encode(fragment);
        RegionHandoffWireMessage decoded_fragment;
        check(encoded_fragment && RegionHandoffWireCodec::decode(*encoded_fragment, decoded_fragment),
              "validate and decode final-delta fragment wire envelope");
        auto first_result = assembler.accept(42, decoded_fragment);
        check(first_result.status == RegionHandoffFinalDeltaAssemblyStatus::Accepted,
              "accept out-of-order final-delta fragment");
        check(assembler.buffered_bytes() > 0 && assembler.active_transfers() == 1,
              "reserve bounded reassembly storage");
        check(assembler.accept(42, decoded_fragment).status ==
                  RegionHandoffFinalDeltaAssemblyStatus::Rejected,
              "reject duplicate final-delta fragment");
        fragment.message_sequence = 2;
        fragment.payload = (*delta_chunks)[0];
        encoded_fragment = RegionHandoffWireCodec::encode(fragment);
        check(encoded_fragment && RegionHandoffWireCodec::decode(*encoded_fragment, decoded_fragment),
              "decode remaining final-delta fragment");
        assembled = assembler.accept(42, decoded_fragment);
        check(assembled.status == RegionHandoffFinalDeltaAssemblyStatus::Complete &&
              assembled.delta_sequence == oversized_delta.sequence,
              "complete final-delta reassembly after all fragments arrive");
        ReplicationBatch reassembled_delta;
        check(RegionHandoffReplicationCodec::decode_delta(
                  assembled.encoded_delta, assembled.delta_sequence, reassembled_delta) &&
              reassembled_delta.entities.size() == oversized_delta.entities.size(),
              "decode reassembled replication delta");
        check(assembler.buffered_bytes() == 0 && assembler.active_transfers() == 0,
              "release reassembly reservation after completion");
    }

    RegionHandoffFinalDeltaAssemblyLimits tiny_assembly_limits;
    tiny_assembly_limits.max_buffered_bytes = 64;
    tiny_assembly_limits.max_buffered_bytes_per_peer = 64;
    RegionHandoffFinalDeltaAssembler quota_assembler(tiny_assembly_limits);
    if (delta_chunks && !delta_chunks->empty()) {
        RegionHandoffWireMessage fragment;
        fragment.kind = RegionHandoffMessageKind::FinalDeltaChunk;
        fragment.transfer_id = 902;
        fragment.sender = {10};
        fragment.target = {20};
        fragment.region = {7};
        fragment.source_epoch = 3;
        fragment.message_sequence = 1;
        fragment.payload = delta_chunks->front();
        check(quota_assembler.accept(42, fragment).status ==
                  RegionHandoffFinalDeltaAssemblyStatus::Rejected &&
              quota_assembler.buffered_bytes() == 0,
              "reject fragment transfer before allocation when byte quota is too small");
    }

    RegionHandoffFinalDeltaAssembler expiry_assembler;
    if (delta_chunks && !delta_chunks->empty()) {
        RegionHandoffWireMessage fragment;
        fragment.kind = RegionHandoffMessageKind::FinalDeltaChunk;
        fragment.transfer_id = 903;
        fragment.sender = {10};
        fragment.target = {20};
        fragment.region = {7};
        fragment.source_epoch = 3;
        fragment.message_sequence = 1;
        fragment.payload = delta_chunks->front();
        const auto now = RegionHandoffFinalDeltaAssembler::Clock::now();
        check(expiry_assembler.accept(42, fragment, now).status ==
                  RegionHandoffFinalDeltaAssemblyStatus::Accepted,
              "begin a partial final-delta assembly");
        check(expiry_assembler.expire(now + std::chrono::seconds(11)) == 1 &&
              expiry_assembler.buffered_bytes() == 0,
              "expire incomplete final-delta assembly and release memory");
    }

    auto invalid_delta = source_delta;
    invalid_delta.entities[0].state.position.x = std::numeric_limits<double>::quiet_NaN();
    check(!RegionHandoffReplicationCodec::encode_delta(invalid_delta),
          "reject non-finite replication state");

    TestIdentitySource identities;
    identities.peers.emplace(42, AuthenticatedServerPeer{42, {10}});
    std::vector<RegionHandoffWireMessage> delivered;
    std::vector<std::pair<dwe::core::SessionId, ServerControlFrame>> queued;
    std::vector<RegionHandoffWireMessage> control_messages;
    RegionHandoffDispatcherLimits limits;
    limits.max_reserved_bytes = 10;
    limits.max_reserved_bytes_per_peer = 10;
    limits.max_active_transfers = 4;
    limits.max_transfers_per_peer = 2;
    limits.max_control_sequence_entries = 2;

    RegionHandoffControlPlaneDispatcher dispatcher(
        {20}, identities,
        [&](dwe::core::SessionId session, ServerControlFrame frame) {
            queued.emplace_back(session, std::move(frame));
            return true;
        },
        [&](dwe::core::SessionId, ServerID peer, const RegionHandoffWireMessage& message) {
            if (peer != ServerID{10}) return false;
            delivered.push_back(message);
            return true;
        }, limits,
        [&](dwe::core::SessionId, ServerID peer, const RegionHandoffWireMessage& message) {
            if (peer != ServerID{10}) return false;
            control_messages.push_back(message);
            return true;
        });

    ControlPlaneServiceEvent event;
    event.kind = ControlPlaneServiceEventKind::PeerAuthenticated;
    event.session = 42;
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::PeerBound,
          "bind authenticated peer event");
    check(dispatcher.bound_peers() == 1, "publish one bound peer");

    event.kind = ControlPlaneServiceEventKind::FrameReceived;
    event.frame = frame_for(manifest(77, 5));
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::MessageDispatched,
          "accept bounded manifest");
    check(dispatcher.active_transfers() == 1 && dispatcher.reserved_bytes() == 5,
          "reserve declared snapshot bytes");
    check(!dispatcher.complete_transfer(42, 77),
          "reject successful completion before all declared snapshot chunks arrive");

    auto over_quota = manifest(78, 6);
    event.frame = frame_for(over_quota);
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::Rejected,
          "reject manifest exceeding aggregate reserved-byte quota");
    check(dispatcher.active_transfers() == 1 && dispatcher.reserved_bytes() == 5,
          "quota rejection leaves existing transfer unchanged");

    RegionHandoffWireMessage chunk;
    chunk.kind = RegionHandoffMessageKind::SnapshotChunk;
    chunk.transfer_id = 77;
    chunk.sender = {10};
    chunk.target = {20};
    chunk.region = {7};
    chunk.source_epoch = 3;
    chunk.message_sequence = 2;
    put_u32(chunk.payload, 0);
    chunk.payload.insert(chunk.payload.end(), {1, 2, 3, 4, 5});
    event.frame = frame_for(chunk);
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::MessageDispatched,
          "accept first bounded snapshot chunk");

    auto duplicate_chunk = chunk;
    duplicate_chunk.message_sequence = 3;
    event.frame = frame_for(duplicate_chunk);
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::Rejected,
          "reject duplicate chunk index");

    RegionHandoffWireMessage delta;
    delta.kind = RegionHandoffMessageKind::FinalDelta;
    delta.transfer_id = 77;
    delta.sender = {10};
    delta.target = {20};
    delta.region = {7};
    delta.source_epoch = 3;
    delta.message_sequence = 3;
    put_u64(delta.payload, 13);
    delta.payload.push_back(0xaa);
    RegionHandoffWireMessage interleaved_ack;
    interleaved_ack.kind = RegionHandoffMessageKind::Ack;
    interleaved_ack.transfer_id = 77;
    interleaved_ack.sender = {10};
    interleaved_ack.target = {20};
    interleaved_ack.region = {7};
    interleaved_ack.source_epoch = 3;
    interleaved_ack.message_sequence = 3;
    put_u64(interleaved_ack.payload, 2);
    interleaved_ack.payload.push_back(0);
    event.frame = frame_for(interleaved_ack);
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::MessageDispatched,
          "accept control message in the same inbound transfer sequence");

    delta.message_sequence = 3;
    event.frame = frame_for(delta);
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::Rejected,
          "reject data frame replayed behind an accepted control sequence");
    delta.message_sequence = 4;
    event.frame = frame_for(delta);
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::MessageDispatched,
          "accept final delta after the shared inbound sequence advances");
    check(delivered.size() == 3, "dispatch manifest, chunk and final delta to host callback");
    check(dispatcher.complete_transfer(42, 77),
          "complete committed transfer and release its reservation immediately");
    check(dispatcher.active_transfers() == 0 && dispatcher.reserved_bytes() == 0 &&
          dispatcher.reserved_bytes_for(42) == 0,
          "completed transfer releases global and per-peer quotas");
    check(!dispatcher.complete_transfer(42, 77),
          "reject duplicate completion for an unknown active transfer");
    event.frame = frame_for(delta);
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::Rejected,
          "reject delayed final-delta replay while completed-transfer tombstone is active");

    // ACK/NACK/STATUS are control-plane messages and do not require a receiving
    // snapshot transfer on this endpoint. Their sequence is replay-protected.
    RegionHandoffWireMessage ack;
    ack.kind = RegionHandoffMessageKind::Ack;
    ack.transfer_id = 88;
    ack.sender = {10};
    ack.target = {20};
    ack.region = {7};
    ack.source_epoch = 3;
    ack.message_sequence = 1;
    put_u64(ack.payload, 3);
    ack.payload.push_back(0);
    event.kind = ControlPlaneServiceEventKind::FrameReceived;
    const auto control_sequence_start = std::chrono::steady_clock::now();
    event.frame = frame_for(ack);
    check(dispatcher.consume(event, control_sequence_start) ==
              RegionHandoffDispatchResult::MessageDispatched,
          "dispatch ACK without requiring an inbound snapshot transfer");
    check(control_messages.size() == 1 && control_messages.back().kind == RegionHandoffMessageKind::Ack,
          "deliver ACK to host control callback");
    check(dispatcher.consume(event, control_sequence_start) == RegionHandoffDispatchResult::Rejected,
          "reject replayed ACK sequence");
    check(dispatcher.expire(control_sequence_start + limits.transfer_timeout +
                            std::chrono::milliseconds(1)) == 0,
          "expire idle control-only sequence state without an active transfer");
    check(dispatcher.consume(event, control_sequence_start + limits.transfer_timeout +
                             std::chrono::milliseconds(2)) ==
              RegionHandoffDispatchResult::MessageDispatched,
          "accept a fresh control sequence after idle replay state expires");
    RegionHandoffWireMessage status;
    status.kind = RegionHandoffMessageKind::Status;
    status.transfer_id = 89;
    status.sender = {10};
    status.target = {20};
    status.region = {7};
    status.source_epoch = 3;
    status.message_sequence = 1;
    status.payload = {1, 0, 0, 0, 0, 0, 0, 3, 0};
    event.frame = frame_for(status);
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::Rejected,
          "bound control-message replay state against arbitrary transfer IDs");

    check(dispatcher.send_ack(42, 88, {7}, 3, 3),
          "send ACK over authenticated control-plane adapter");
    check(queued.size() == 1 && queued.front().first == 42 &&
          queued.front().second.kind == ServerControlFrameKind::Handoff,
          "wrap outbound ACK in Handoff frame for authenticated session");

    event.kind = ControlPlaneServiceEventKind::PeerDisconnected;
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::PeerUnbound,
          "unbind disconnected peer");
    check(dispatcher.active_transfers() == 0 && dispatcher.reserved_bytes() == 0 &&
          dispatcher.bound_peers() == 0,
          "disconnect releases peer transfer state and all reserved quota");

    // ABORT on an active inbound transfer is a control-plane event. The host
    // must receive it before dispatcher quota/state is released; it must not be
    // mistaken for a snapshot/data callback.
    TestIdentitySource abort_identities;
    abort_identities.peers.emplace(46, AuthenticatedServerPeer{46, {10}});
    std::vector<RegionHandoffWireMessage> abort_data_messages;
    std::vector<RegionHandoffWireMessage> abort_control_messages;
    bool accept_active_abort = false;
    RegionHandoffControlPlaneDispatcher abort_dispatcher(
        {20}, abort_identities,
        [](dwe::core::SessionId, ServerControlFrame) { return true; },
        [&](dwe::core::SessionId, ServerID, const RegionHandoffWireMessage& message) {
            abort_data_messages.push_back(message);
            return true;
        }, {},
        [&](dwe::core::SessionId session, ServerID peer,
            const RegionHandoffWireMessage& message) {
            check(session == 46 && peer == ServerID{10},
                  "active ABORT control callback retains authenticated identity");
            abort_control_messages.push_back(message);
            return accept_active_abort;
        });
    ControlPlaneServiceEvent abort_event;
    abort_event.kind = ControlPlaneServiceEventKind::PeerAuthenticated;
    abort_event.session = 46;
    check(abort_dispatcher.consume(abort_event) == RegionHandoffDispatchResult::PeerBound,
          "bind peer for active ABORT test");
    abort_event.kind = ControlPlaneServiceEventKind::FrameReceived;
    abort_event.frame = frame_for(manifest(301, 5));
    check(abort_dispatcher.consume(abort_event) == RegionHandoffDispatchResult::MessageDispatched &&
          abort_dispatcher.active_transfers() == 1 &&
          abort_dispatcher.reserved_bytes() == 5,
          "reserve active transfer before ABORT");
    RegionHandoffWireMessage active_abort;
    active_abort.kind = RegionHandoffMessageKind::Abort;
    active_abort.transfer_id = 301;
    active_abort.sender = {10};
    active_abort.target = {20};
    active_abort.region = {7};
    active_abort.source_epoch = 3;
    active_abort.message_sequence = 2;
    active_abort.payload = {1};
    abort_event.frame = frame_for(active_abort);
    check(abort_dispatcher.consume(abort_event) == RegionHandoffDispatchResult::Rejected,
          "keep active transfer when host rejects ABORT");
    check(abort_dispatcher.active_transfers() == 1 &&
          abort_dispatcher.reserved_bytes() == 5 &&
          abort_dispatcher.reserved_bytes_for(46) == 5,
          "rejected ABORT preserves transfer state and reserved quota");
    accept_active_abort = true;
    check(abort_dispatcher.consume(abort_event) == RegionHandoffDispatchResult::MessageDispatched,
          "dispatch ABORT for an active transfer through control callback");
    check(abort_control_messages.size() == 2 &&
          abort_control_messages.back().kind == RegionHandoffMessageKind::Abort &&
          abort_data_messages.size() == 1,
          "active ABORT is not misrouted to snapshot/data callback");
    check(abort_dispatcher.active_transfers() == 0 &&
          abort_dispatcher.reserved_bytes() == 0 &&
          abort_dispatcher.reserved_bytes_for(46) == 0,
          "accepted active ABORT releases transfer reservations");
    check(abort_dispatcher.consume(abort_event) == RegionHandoffDispatchResult::Rejected,
          "reject replayed active ABORT after transfer cleanup");

    // Transfer deadlines are hard inactivity bounds even if the host forgets
    // to call expire() before another frame or completion arrives.
    TestIdentitySource expiry_identities;
    expiry_identities.peers.emplace(43, AuthenticatedServerPeer{43, {10}});
    int interrupted_transfers = 0;
    RegionHandoffControlPlaneDispatcher expiry_dispatcher(
        {20}, expiry_identities,
        [](dwe::core::SessionId, ServerControlFrame) { return true; },
        [](dwe::core::SessionId, ServerID, const RegionHandoffWireMessage&) { return true; },
        limits, {},
        [&](dwe::core::SessionId session, ServerID peer, std::uint64_t transfer_id, RegionID region, std::uint64_t epoch, RegionHandoffInterruptionReason reason) {
            check(session == 43 && peer == ServerID{10} && transfer_id == 99 && region == RegionID{7} && epoch == 3 && reason == RegionHandoffInterruptionReason::TimedOut, "timeout interruption callback carries authenticated transfer identity");
            ++interrupted_transfers;
        });
    ControlPlaneServiceEvent expiry_event;
    expiry_event.kind = ControlPlaneServiceEventKind::PeerAuthenticated;
    expiry_event.session = 43;
    check(expiry_dispatcher.consume(expiry_event) == RegionHandoffDispatchResult::PeerBound,
          "bind peer for hard transfer-deadline checks");
    const auto transfer_start = std::chrono::steady_clock::now();
    expiry_event.kind = ControlPlaneServiceEventKind::FrameReceived;
    expiry_event.frame = frame_for(manifest(99, 5));
    check(expiry_dispatcher.consume(expiry_event, transfer_start) ==
              RegionHandoffDispatchResult::MessageDispatched,
          "admit transfer for late-frame deadline check");
    RegionHandoffWireMessage late_chunk;
    late_chunk.kind = RegionHandoffMessageKind::SnapshotChunk;
    late_chunk.transfer_id = 99;
    late_chunk.sender = {10};
    late_chunk.target = {20};
    late_chunk.region = {7};
    late_chunk.source_epoch = 3;
    late_chunk.message_sequence = 2;
    put_u32(late_chunk.payload, 0);
    late_chunk.payload.insert(late_chunk.payload.end(), {1, 2, 3, 4, 5});
    expiry_event.frame = frame_for(late_chunk);
    const auto after_timeout = transfer_start + limits.transfer_timeout +
                               std::chrono::milliseconds(1);
    check(expiry_dispatcher.consume(expiry_event, after_timeout) ==
              RegionHandoffDispatchResult::Rejected,
          "reject late snapshot frame after transfer inactivity deadline");
    check(expiry_dispatcher.active_transfers() == 0 &&
          expiry_dispatcher.reserved_bytes() == 0,
          "late frame expires transfer and releases reserved quota");
    check(interrupted_transfers == 1, "late transfer timeout notifies host to abort matching handoff");

    expiry_event.frame = frame_for(manifest(100, 5));
    check(expiry_dispatcher.consume(expiry_event, transfer_start) ==
              RegionHandoffDispatchResult::MessageDispatched,
          "admit second transfer for completion-deadline check");
    check(!expiry_dispatcher.complete_transfer(43, 100, after_timeout),
          "reject completion after transfer deadline");
    check(expiry_dispatcher.active_transfers() == 0 &&
          expiry_dispatcher.reserved_bytes() == 0,
          "expired completion releases active transfer reservation");

    // Control messages must not bypass an expired active transfer deadline.
    TestIdentitySource control_expiry_identities;
    control_expiry_identities.peers.emplace(44, AuthenticatedServerPeer{44, {10}});
    int control_dispatches = 0;
    RegionHandoffControlPlaneDispatcher control_expiry_dispatcher(
        {20}, control_expiry_identities,
        [](dwe::core::SessionId, ServerControlFrame) { return true; },
        [](dwe::core::SessionId, ServerID, const RegionHandoffWireMessage&) { return true; },
        limits,
        [&](dwe::core::SessionId, ServerID, const RegionHandoffWireMessage&) {
            ++control_dispatches;
            return true;
        });
    ControlPlaneServiceEvent control_expiry_event;
    control_expiry_event.kind = ControlPlaneServiceEventKind::PeerAuthenticated;
    control_expiry_event.session = 44;
    check(control_expiry_dispatcher.consume(control_expiry_event) ==
              RegionHandoffDispatchResult::PeerBound,
          "bind peer for expired control-message check");
    control_expiry_event.kind = ControlPlaneServiceEventKind::FrameReceived;
    control_expiry_event.frame = frame_for(manifest(101, 5));
    check(control_expiry_dispatcher.consume(control_expiry_event, transfer_start) ==
              RegionHandoffDispatchResult::MessageDispatched,
          "admit transfer before late control message");
    RegionHandoffWireMessage late_ack;
    late_ack.kind = RegionHandoffMessageKind::Ack;
    late_ack.transfer_id = 101;
    late_ack.sender = {10};
    late_ack.target = {20};
    late_ack.region = {7};
    late_ack.source_epoch = 3;
    late_ack.message_sequence = 2;
    put_u64(late_ack.payload, 1);
    late_ack.payload.push_back(0);
    control_expiry_event.frame = frame_for(late_ack);
    check(control_expiry_dispatcher.consume(control_expiry_event, after_timeout) ==
              RegionHandoffDispatchResult::Rejected,
          "reject control message after active transfer deadline");
    check(control_dispatches == 0 &&
          control_expiry_dispatcher.active_transfers() == 0 &&
          control_expiry_dispatcher.reserved_bytes() == 0,
          "late control message cannot dispatch and releases expired transfer quota");


    // The host lifecycle callback must also cover the periodic-expire path and
    // peer teardown, not only late frames and completion attempts.
    TestIdentitySource lifecycle_identities;
    lifecycle_identities.peers.emplace(45, AuthenticatedServerPeer{45, {10}});
    std::vector<std::pair<std::uint64_t, RegionHandoffInterruptionReason>> lifecycle_interruptions;
    RegionHandoffControlPlaneDispatcher lifecycle_dispatcher(
        {20}, lifecycle_identities,
        [](dwe::core::SessionId, ServerControlFrame) { return true; },
        [](dwe::core::SessionId, ServerID, const RegionHandoffWireMessage&) { return true; },
        limits, {},
        [&](dwe::core::SessionId session, ServerID peer, std::uint64_t transfer_id,
            RegionID region, std::uint64_t epoch, RegionHandoffInterruptionReason reason) {
            check(session == 45 && peer == ServerID{10} && region == RegionID{7} && epoch == 3,
                  "lifecycle interruption callback preserves authenticated peer and region identity");
            lifecycle_interruptions.emplace_back(transfer_id, reason);
        });
    ControlPlaneServiceEvent lifecycle_event;
    lifecycle_event.kind = ControlPlaneServiceEventKind::PeerAuthenticated;
    lifecycle_event.session = 45;
    check(lifecycle_dispatcher.consume(lifecycle_event) == RegionHandoffDispatchResult::PeerBound,
          "bind peer for lifecycle interruption coverage");
    const auto lifecycle_start = std::chrono::steady_clock::now();
    lifecycle_event.kind = ControlPlaneServiceEventKind::FrameReceived;
    lifecycle_event.frame = frame_for(manifest(201, 5));
    check(lifecycle_dispatcher.consume(lifecycle_event, lifecycle_start) ==
              RegionHandoffDispatchResult::MessageDispatched,
          "admit transfer for periodic expiry callback");
    const auto lifecycle_expiry = lifecycle_start + limits.transfer_timeout +
                                  std::chrono::milliseconds(1);
    check(lifecycle_dispatcher.expire(lifecycle_expiry) == 1 &&
          lifecycle_interruptions.size() == 1 &&
          lifecycle_interruptions.back().first == 201 &&
          lifecycle_interruptions.back().second == RegionHandoffInterruptionReason::TimedOut,
          "periodic expire notifies host before discarding timed-out transfer");

    lifecycle_event.frame = frame_for(manifest(202, 5));
    check(lifecycle_dispatcher.consume(lifecycle_event, lifecycle_expiry +
                                       std::chrono::milliseconds(1)) ==
              RegionHandoffDispatchResult::MessageDispatched,
          "admit another transfer before peer teardown");
    lifecycle_event.kind = ControlPlaneServiceEventKind::PeerDisconnected;
    check(lifecycle_dispatcher.consume(lifecycle_event) == RegionHandoffDispatchResult::PeerUnbound,
          "unbind peer with active handoff transfer");
    check(lifecycle_interruptions.size() == 2 &&
          lifecycle_interruptions.back().first == 202 &&
          lifecycle_interruptions.back().second == RegionHandoffInterruptionReason::PeerUnavailable,
          "peer disconnect notifies host before discarding active handoff transfer");
    check(lifecycle_dispatcher.active_transfers() == 0 &&
          lifecycle_dispatcher.reserved_bytes() == 0,
          "peer teardown releases transfer reservations after lifecycle notification");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region handoff control-plane dispatcher tests: PASS\n";
    return failures ? 1 : 0;
}
