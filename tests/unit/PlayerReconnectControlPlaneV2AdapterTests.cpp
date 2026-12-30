#include "dwe/world/PlayerReconnectControlPlaneV2Adapter.h"

#include <array>
#include <iostream>
#include <vector>

using namespace dwe::world;

namespace {
class TestTransport final : public IAuthenticatedServerTransport {
public:
    std::optional<AuthenticatedServerPeer> peer;
    std::optional<AuthenticatedServerPeer> authenticated_peer(
        dwe::core::SessionId) const override { return peer; }
};
class TestSigner final : public IPlayerReconnectCredentialSigner {
public:
    mutable bool fail{false};
    mutable int calls{0};
    bool sign(const PlayerReconnectCredentialClaims& claims,
              std::span<std::uint8_t, 64> signature) const override {
        ++calls;
        if (fail || !player_reconnect_credential_signing_bytes(claims)) return false;
        std::fill(signature.begin(), signature.end(), 0xa5);
        return true;
    }
};
}

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    TestTransport transport;
    transport.peer = AuthenticatedServerPeer{7, ServerID{22}};
    TestSigner signer;
    std::uint64_t now = 1000;
    int queued = 0;
    ServerControlFrame queued_frame;
    PlayerReconnectControlV2SigningConfig config;
    config.issuer = {44};
    config.key_id = "issuer-key";
    config.credential_lifetime_seconds = 20;
    PlayerReconnectControlPlaneV2Adapter adapter(
        ServerID{12}, transport, signer,
        [&](dwe::core::SessionId session, ServerControlFrame frame) {
            check(session == 7, "queue uses authenticated session");
            ++queued;
            queued_frame = std::move(frame);
            return true;
        }, [&] { return now; }, config);

    PlayerReconnectControlMessage request;
    request.kind = PlayerReconnectControlKind::Request;
    request.request_id = 501;
    request.player = 9001;
    request.region = {700};
    request.requester = {12};
    request.target = {22};
    request.ownership_epoch = 8;

    check(adapter.send_request(7, request), "valid request signed and queued");
    check(queued == 1 && signer.calls == 1, "one signer call and one queued frame");
    check(queued_frame.kind == ServerControlFrameKind::Reconnect,
          "queued frame uses reconnect channel");
    PlayerReconnectControlEnvelopeV2 decoded;
    check(PlayerReconnectControlCodecV2::decode(queued_frame.payload, decoded),
          "queued payload decodes as DWRC v2");
    check(decoded.credential.claims.issuer == ServerID{44} &&
          decoded.credential.claims.player == request.player &&
          decoded.credential.claims.audience == request.target &&
          decoded.credential.claims.requester == request.requester &&
          decoded.credential.claims.issued_at_unix == 1000 &&
          decoded.credential.claims.expires_at_unix == 1020,
          "signed claims bind request and configured validity window");

    const auto reject_without_queue = [&](const PlayerReconnectControlMessage& candidate,
                                          const char* label) {
        const int before = queued;
        check(!adapter.send_request(7, candidate), label);
        check(queued == before, "rejected request is not queued");
    };
    auto wrong_target = request;
    wrong_target.target = {23};
    reject_without_queue(wrong_target, "reject target differing from authenticated peer");

    auto wrong_kind = request;
    wrong_kind.kind = PlayerReconnectControlKind::Accepted;
    reject_without_queue(wrong_kind, "reject non-request v2 message");

    now = 0;
    reject_without_queue(request, "reject zero clock");
    now = UINT64_MAX - 5;
    reject_without_queue(request, "reject expiry timestamp overflow");
    now = 1000;

    signer.fail = true;
    reject_without_queue(request, "reject signer failure");
    signer.fail = false;

    auto too_long = config;
    too_long.credential_lifetime_seconds = 31;
    PlayerReconnectControlPlaneV2Adapter invalid_policy(
        ServerID{12}, transport, signer, [](auto, auto) { return true; },
        [&] { return now; }, too_long);
    check(!invalid_policy.send_request(7, request),
          "reject lifetime exceeding credential policy");

    transport.peer = AuthenticatedServerPeer{8, ServerID{23}};
    reject_without_queue(request, "reject stale or mismatched authenticated peer");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Player reconnect DWRC v2 adapter tests: PASS\n";
    return failures ? 1 : 0;
}
