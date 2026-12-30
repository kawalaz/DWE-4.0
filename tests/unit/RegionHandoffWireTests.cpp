#include "dwe/world/RegionHandoffWire.h"
#include "dwe/world/RegionHandoffControlPlaneAdapter.h"

#include <iostream>
#include <limits>

using namespace dwe::world;

class TestAuthenticatedServerTransport final : public IAuthenticatedServerTransport {
public:
    std::optional<AuthenticatedServerPeer> authenticated_peer(dwe::core::SessionId session) const override {
        const auto it = identities.find(session);
        return it == identities.end() ? std::nullopt : std::optional<AuthenticatedServerPeer>(it->second);
    }
    std::unordered_map<dwe::core::SessionId, AuthenticatedServerPeer> identities;
};

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    RegionHandoffWireMessage manifest;
    manifest.kind = RegionHandoffMessageKind::Manifest;
    manifest.transfer_id = 9001;
    manifest.sender = {10};
    manifest.target = {20};
    manifest.region = {7};
    manifest.source_epoch = 4;
    manifest.message_sequence = 1;
    // snapshot sequence, checksum, entity count, payload bytes, chunk count
    manifest.payload = {0,0,0,0,0,0,0,12, 1,2,3,4,5,6,7,8,
                        0,0,0,2, 0,0,16,0, 0,0,0,4};

    auto encoded = RegionHandoffWireCodec::encode(manifest);
    check(encoded.has_value(), "encode valid manifest");
    if (!encoded) return 1;
    RegionHandoffWireMessage decoded;
    check(RegionHandoffWireCodec::decode(*encoded, decoded), "decode valid manifest");
    check(decoded.kind == manifest.kind && decoded.transfer_id == 9001 &&
          decoded.sender == ServerID{10} && decoded.target == ServerID{20} &&
          decoded.region == RegionID{7} && decoded.source_epoch == 4 &&
          decoded.message_sequence == 1 && decoded.payload == manifest.payload,
          "manifest round-trip preserves all identity and payload fields");

    auto bad = *encoded;
    bad[4] = 99;
    check(!RegionHandoffWireCodec::decode(bad, decoded), "reject unsupported protocol version");
    bad = *encoded;
    bad[6] = 1;
    check(!RegionHandoffWireCodec::decode(bad, decoded), "reject nonzero reserved flags");
    bad = *encoded;
    bad.pop_back();
    check(!RegionHandoffWireCodec::decode(bad, decoded), "reject truncated frame");
    bad = *encoded;
    bad.push_back(0);
    check(!RegionHandoffWireCodec::decode(bad, decoded), "reject trailing bytes");

    auto chunk = manifest;
    chunk.kind = RegionHandoffMessageKind::SnapshotChunk;
    chunk.message_sequence = 2;
    chunk.payload = {0,0,0,1, 0xaa,0xbb,0xcc};
    auto chunk_wire = RegionHandoffWireCodec::encode(chunk);
    check(chunk_wire && RegionHandoffWireCodec::decode(*chunk_wire, decoded) &&
          decoded.payload == chunk.payload, "round-trip snapshot chunk");
    chunk.payload = {0,0,0,0};
    check(!RegionHandoffWireCodec::encode(chunk), "reject empty snapshot chunk");
    chunk.payload = {0,0,16,0,1};
    check(!RegionHandoffWireCodec::encode(chunk), "reject chunk index outside configured cap");

    auto delta = manifest;
    delta.kind = RegionHandoffMessageKind::FinalDelta;
    delta.message_sequence = 3;
    delta.payload = {0,0,0,0,0,0,0,13, 0x44};
    auto delta_wire = RegionHandoffWireCodec::encode(delta);
    check(delta_wire && RegionHandoffWireCodec::decode(*delta_wire, decoded),
          "round-trip final delta envelope");

    auto ack = manifest;
    ack.kind = RegionHandoffMessageKind::Ack;
    ack.message_sequence = 4;
    ack.payload = {0,0,0,0,0,0,0,3,0};
    check(RegionHandoffWireCodec::encode(ack).has_value(), "accept fixed-width ACK");
    ack.payload.pop_back();
    check(!RegionHandoffWireCodec::encode(ack), "reject malformed ACK");

    auto abort = manifest;
    abort.kind = RegionHandoffMessageKind::Abort;
    abort.message_sequence = 5;
    abort.payload = {1};
    check(RegionHandoffWireCodec::encode(abort).has_value(), "accept fixed-width abort reason");

    const auto ack_payload = RegionHandoffControlPayloadCodec::encode_sequence_reason(42, 3);
    const auto decoded_ack = RegionHandoffControlPayloadCodec::decode_sequence_reason(ack_payload);
    check(decoded_ack && decoded_ack->sequence == 42 && decoded_ack->reason == 3,
          "typed ACK/NACK payload round-trip");
    check(!RegionHandoffControlPayloadCodec::decode_sequence_reason(std::vector<std::uint8_t>{0,0}),
          "typed ACK/NACK decoder rejects truncated payload");
    check(RegionHandoffControlPayloadCodec::encode_sequence_reason(0, 0).empty(),
          "typed ACK/NACK encoder rejects zero sequence");
    const auto status_payload = RegionHandoffControlPayloadCodec::encode_status(6, 77);
    const auto decoded_status = RegionHandoffControlPayloadCodec::decode_status(status_payload);
    check(decoded_status && decoded_status->phase == 6 && decoded_status->last_sequence == 77,
          "typed STATUS payload round-trip");
    check(!RegionHandoffControlPayloadCodec::decode_status(std::vector<std::uint8_t>{11,0,0,0,0,0,0,0,1}),
          "typed STATUS decoder rejects unknown phase");
    const auto abort_payload = RegionHandoffControlPayloadCodec::encode_abort(2);
    const auto decoded_abort = RegionHandoffControlPayloadCodec::decode_abort(abort_payload);
    check(decoded_abort && decoded_abort->reason == 2, "typed ABORT payload round-trip");
    check(!RegionHandoffControlPayloadCodec::decode_abort(std::vector<std::uint8_t>{8}),
          "typed ABORT decoder rejects unknown reason");

    auto invalid_identity = manifest;
    invalid_identity.target = invalid_identity.sender;
    check(!RegionHandoffWireCodec::encode(invalid_identity), "reject self-directed peer frame");
    invalid_identity = manifest;
    invalid_identity.source_epoch = 0;
    check(!RegionHandoffWireCodec::encode(invalid_identity), "reject zero source epoch");

    RegionHandoffWireLimits small;
    small.max_frame_bytes = 80;
    small.max_chunk_bytes = 8;
    small.max_payload_bytes = 64;
    small.max_chunks = 4;
    chunk.payload = {0,0,0,0,1,2,3,4,5,6,7,8,9};
    check(!RegionHandoffWireCodec::encode(chunk, small), "enforce per-chunk byte limit");
    auto too_large = *encoded;
    check(!RegionHandoffWireCodec::decode(too_large, decoded, small),
          "enforce per-frame byte limit");

    // One remote peer is allowed; the second distinct peer must be rejected until unbind().
    RegionHandoffPeerDirectory peers({20}, 1);
    TestAuthenticatedServerTransport transport;
    check(!peers.bind_from_transport(100, transport), "fail closed when transport has no verified identity");
    transport.identities.emplace(100, AuthenticatedServerPeer{100, {10}});
    check(peers.bind_from_transport(100, transport), "bind identity supplied by authenticated transport");
    check(!peers.bind_from_transport(100, transport), "reject duplicate session binding");
    transport.identities.emplace(101, AuthenticatedServerPeer{101, {10}});
    check(!peers.bind_from_transport(101, transport), "reject duplicate peer binding");
    transport.identities.emplace(102, AuthenticatedServerPeer{102, {20}});
    check(!peers.bind_from_transport(102, transport), "reject local server as peer");
    transport.identities.emplace(104, AuthenticatedServerPeer{999, {11}});
    check(!peers.bind_from_transport(104, transport), "reject identity for a different session");
    check(peers.peer_for(100) == ServerID{10}, "resolve peer by authenticated session");
    check(peers.validate_inbound(100, manifest), "accept matching authenticated sender and target");

    auto forged = manifest;
    forged.sender = {11};
    check(!peers.validate_inbound(100, forged), "reject claimed sender that differs from transport identity");
    forged = manifest;
    forged.target = {99};
    check(!peers.validate_inbound(100, forged), "reject frame addressed to another server");
    transport.identities.emplace(103, AuthenticatedServerPeer{103, {12}});
    check(!peers.bind_from_transport(103, transport), "enforce peer table capacity");
    check(peers.unbind(100) && !peers.peer_for(100), "unbind peer session");
    check(peers.bind_from_transport(103, transport), "reuse capacity after unbind");

    // The control-plane adapter wraps DWHT in the reliable TLS Handoff frame and
    // verifies the live mTLS identity again when receiving it.
    std::vector<std::pair<dwe::core::SessionId, ServerControlFrame>> queued;
    RegionHandoffControlPlaneAdapter adapter(
        {20}, transport,
        [&](dwe::core::SessionId session, ServerControlFrame frame) {
            queued.emplace_back(session, std::move(frame));
            return true;
        });
    check(adapter.bind_session(100), "bind adapter from authenticated control-plane identity");
    auto outbound = manifest;
    outbound.sender = {20};
    outbound.target = {10};
    check(adapter.send(100, outbound), "queue encoded handoff over control-plane frame");
    check(queued.size() == 1 && queued[0].first == 100 &&
          queued[0].second.kind == ServerControlFrameKind::Handoff,
          "adapter uses Handoff frame kind and preserves target session");
    RegionHandoffWireMessage received;
    auto inbound_message = manifest;
    inbound_message.sender = {10};
    inbound_message.target = {20};
    const auto inbound_encoded = RegionHandoffWireCodec::encode(inbound_message);
    ServerControlFrame inbound_frame{ServerControlFrameKind::Handoff,
                                     inbound_encoded.value_or(std::vector<std::uint8_t>{})};
    check(inbound_encoded && adapter.receive(100, inbound_frame, received) &&
          received.sender == ServerID{10} && received.target == ServerID{20},
          "adapter validates inbound DWHT identity against mTLS peer");
    auto forged_wire = inbound_frame;
    auto forged_message = inbound_message;
    forged_message.sender = {11};
    const auto forged_encoded = RegionHandoffWireCodec::encode(forged_message);
    if (forged_encoded) forged_wire.payload = *forged_encoded;
    check(!adapter.receive(100, forged_wire, received),
          "adapter rejects forged sender despite valid authenticated session");
    auto wrong_frame = inbound_frame;
    wrong_frame.kind = ServerControlFrameKind::Status;
    check(!adapter.receive(100, wrong_frame, received),
          "adapter rejects non-handoff control frame");
    check(adapter.unbind_session(100) && adapter.peer_count() == 0,
          "adapter removes disconnected session binding");
    check(adapter.bind_session(100), "rebind active authenticated session");
    transport.identities.erase(100);
    check(!adapter.bind_session(100) && adapter.peer_count() == 0,
          "adapter drops stale binding when mTLS identity is no longer published");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Region handoff wire tests: PASS\n";
    return failures ? 1 : 0;
}
