#include "dwe/world/RegionHandoffControlPlaneDispatcher.h"

#include <cstdint>
#include <iostream>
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

    TestIdentitySource identities;
    identities.peers.emplace(42, AuthenticatedServerPeer{42, {10}});
    std::vector<RegionHandoffWireMessage> delivered;
    RegionHandoffDispatcherLimits limits;
    limits.max_reserved_bytes = 10;
    limits.max_reserved_bytes_per_peer = 10;
    limits.max_active_transfers = 4;
    limits.max_transfers_per_peer = 2;

    RegionHandoffControlPlaneDispatcher dispatcher(
        {20}, identities,
        [](dwe::core::SessionId, ServerControlFrame) { return true; },
        [&](dwe::core::SessionId, ServerID peer, const RegionHandoffWireMessage& message) {
            if (peer != ServerID{10}) return false;
            delivered.push_back(message);
            return true;
        }, limits);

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
    event.frame = frame_for(delta);
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::MessageDispatched,
          "accept final delta only after all snapshot bytes arrive");
    check(delivered.size() == 3, "dispatch manifest, chunk and final delta to host callback");

    event.kind = ControlPlaneServiceEventKind::PeerDisconnected;
    check(dispatcher.consume(event) == RegionHandoffDispatchResult::PeerUnbound,
          "unbind disconnected peer");
    check(dispatcher.active_transfers() == 0 && dispatcher.reserved_bytes() == 0 &&
          dispatcher.bound_peers() == 0,
          "disconnect releases peer transfer state and all reserved quota");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region handoff control-plane dispatcher tests: PASS\n";
    return failures ? 1 : 0;
}
