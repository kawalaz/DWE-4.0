#include "dwe/world/PlayerReconnectControlPlaneAdapter.h"

#include <iostream>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace dwe::world;

class TestAuthenticatedPeers final : public IAuthenticatedServerTransport {
public:
    std::optional<AuthenticatedServerPeer> authenticated_peer(
        dwe::core::SessionId session) const override {
        const auto found = peers.find(session);
        return found == peers.end() ? std::nullopt
                                    : std::optional<AuthenticatedServerPeer>(found->second);
    }
    std::unordered_map<dwe::core::SessionId, AuthenticatedServerPeer> peers;
};

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    PlayerReconnectControlMessage request;
    request.kind = PlayerReconnectControlKind::Request;
    request.request_id = 501;
    request.player = 9001;
    request.region = {700};
    request.requester = {1};
    request.target = {2};
    request.ownership_epoch = 8;

    const auto wire = PlayerReconnectControlCodec::encode(request);
    check(wire && wire->size() == 60, "encode fixed-size reconnect request");
    PlayerReconnectControlMessage decoded;
    check(wire && PlayerReconnectControlCodec::decode(*wire, decoded),
          "decode reconnect request");
    check(decoded.kind == request.kind && decoded.request_id == request.request_id &&
          decoded.player == request.player && decoded.region == request.region &&
          decoded.requester == request.requester && decoded.target == request.target &&
          decoded.ownership_epoch == request.ownership_epoch && decoded.reason == 0,
          "round-trip preserves stable identity, routing and ownership fence");

    auto bad = wire.value_or(std::vector<std::uint8_t>{});
    if (!bad.empty()) {
        bad[4] = 9;
        check(!PlayerReconnectControlCodec::decode(bad, decoded),
              "reject unsupported reconnect protocol version");
        bad = *wire;
        bad[6] = 1;
        check(!PlayerReconnectControlCodec::decode(bad, decoded),
              "reject nonzero reserved flags");
        bad = *wire;
        bad[56] = 8;
        check(!PlayerReconnectControlCodec::decode(bad, decoded),
              "reject out-of-range reason code");
        bad = *wire;
        bad.pop_back();
        check(!PlayerReconnectControlCodec::decode(bad, decoded),
              "reject truncated reconnect frame");
    }

    auto invalid = request;
    invalid.target = invalid.requester;
    check(!PlayerReconnectControlCodec::encode(invalid),
          "reject self-directed reconnect request");
    invalid = request;
    invalid.ownership_epoch = 0;
    check(!PlayerReconnectControlCodec::encode(invalid),
          "reject request without ownership epoch");
    invalid = request;
    invalid.player = 0;
    check(!PlayerReconnectControlCodec::encode(invalid),
          "reject anonymous player identity");
    invalid = request;
    invalid.reason = 1;
    check(!PlayerReconnectControlCodec::encode(invalid),
          "request cannot carry a response reason");

    auto response = request;
    response.kind = PlayerReconnectControlKind::Rejected;
    response.reason = 3;
    check(PlayerReconnectControlCodec::encode(response).has_value(),
          "encode bounded rejection response");
    response.kind = PlayerReconnectControlKind::Accepted;
    response.reason = 1;
    check(!PlayerReconnectControlCodec::encode(response),
          "accepted response cannot carry a rejection reason");

    TestAuthenticatedPeers identities;
    identities.peers.emplace(77, AuthenticatedServerPeer{77, {2}});
    std::vector<std::pair<dwe::core::SessionId, ServerControlFrame>> queued;
    PlayerReconnectControlPlaneAdapter origin(
        {1}, identities,
        [&](dwe::core::SessionId session, ServerControlFrame frame) {
            queued.emplace_back(session, std::move(frame));
            return true;
        });
    check(origin.send(77, request), "queue request to authenticated remote owner");
    check(queued.size() == 1 && queued.front().first == 77 &&
          queued.front().second.kind == ServerControlFrameKind::Reconnect,
          "adapter uses reconnect frame kind on the authenticated session");

    const auto outer_wire = ServerControlFrameCodec::encode(queued.front().second);
    ServerControlFrameDecoder outer_decoder;
    std::vector<ServerControlFrame> outer_frames;
    check(outer_wire && outer_decoder.feed(*outer_wire, outer_frames) &&
          outer_frames.size() == 1 &&
          outer_frames.front().kind == ServerControlFrameKind::Reconnect,
          "server control framing accepts and preserves reconnect frame kind");

    PlayerReconnectControlMessage inbound;
    check(origin.receive(77, queued.front().second, inbound) == false,
          "origin rejects its own outbound request as inbound peer traffic");

    TestAuthenticatedPeers remote_identity;
    remote_identity.peers.emplace(77, AuthenticatedServerPeer{77, {1}});
    PlayerReconnectControlPlaneAdapter owner({2}, remote_identity,
        [](dwe::core::SessionId, ServerControlFrame) { return true; });
    check(owner.receive(77, queued.front().second, inbound) &&
          inbound.player == request.player && inbound.region == request.region &&
          inbound.requester == ServerID{1} && inbound.target == ServerID{2},
          "remote owner accepts request only when mTLS identity matches requester");

    auto forged = queued.front().second;
    PlayerReconnectControlMessage forged_message = request;
    forged_message.requester = {3};
    const auto forged_wire = PlayerReconnectControlCodec::encode(forged_message);
    if (forged_wire) forged.payload = *forged_wire;
    check(!owner.receive(77, forged, inbound),
          "reject claimed requester that differs from authenticated peer");

    auto misrouted = request;
    misrouted.target = {3};
    const auto misrouted_wire = PlayerReconnectControlCodec::encode(misrouted);
    ServerControlFrame misrouted_frame{ServerControlFrameKind::Reconnect,
        misrouted_wire.value_or(std::vector<std::uint8_t>{})};
    check(!owner.receive(77, misrouted_frame, inbound),
          "reject request addressed to a different local server");

    ServerControlFrame wrong_kind{ServerControlFrameKind::Status, queued.front().second.payload};
    check(!owner.receive(77, wrong_kind, inbound),
          "reject reconnect payload under another control frame kind");

    PlayerReconnectControlMessage accepted = request;
    accepted.kind = PlayerReconnectControlKind::Accepted;
    const auto accepted_wire = PlayerReconnectControlCodec::encode(accepted);
    ServerControlFrame accepted_frame{ServerControlFrameKind::Reconnect,
        accepted_wire.value_or(std::vector<std::uint8_t>{})};
    TestAuthenticatedPeers requester_identity;
    requester_identity.peers.emplace(77, AuthenticatedServerPeer{77, {2}});
    PlayerReconnectControlPlaneAdapter requester({1}, requester_identity,
        [](dwe::core::SessionId, ServerControlFrame) { return true; });
    check(requester.receive(77, accepted_frame, inbound) &&
          inbound.kind == PlayerReconnectControlKind::Accepted &&
          inbound.requester == ServerID{1} && inbound.target == ServerID{2},
          "requester accepts authenticated response in reverse direction");

    identities.peers[77] = AuthenticatedServerPeer{78, {2}};
    check(!origin.send(77, request),
          "reject stale identity snapshot for a different session id");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Player reconnect control-plane tests: PASS\n";
    return failures ? 1 : 0;
}
