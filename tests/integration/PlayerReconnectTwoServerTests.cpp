#include "dwe/world/PlayerReconnectControlPlaneDispatcher.h"
#include "dwe/world/PlayerReconnectControlPlaneV2Adapter.h"

#include <algorithm>
#include <iostream>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace dwe::world;

namespace {
int failures = 0;
void check(bool value, const char* message) {
    if (!value) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
}
class Peers final : public IAuthenticatedServerTransport {
public:
    std::optional<AuthenticatedServerPeer> authenticated_peer(
        dwe::core::SessionId session) const override {
        const auto it = values.find(session);
        return it == values.end() ? std::nullopt
                                  : std::optional<AuthenticatedServerPeer>{it->second};
    }
    std::unordered_map<dwe::core::SessionId, AuthenticatedServerPeer> values;
};
class Signer final : public IPlayerReconnectCredentialSigner {
public:
    bool sign(const PlayerReconnectCredentialClaims& claims,
              std::span<std::uint8_t, 64> signature) const override {
        if (!player_reconnect_credential_signing_bytes(claims)) return false;
        std::fill(signature.begin(), signature.end(), 0xa5);
        return true;
    }
};
class Verifier final : public IPlayerReconnectCredentialVerifier {
public:
    PlayerReconnectCredentialStatus verify_signature(
        ServerID issuer, std::string_view key,
        std::span<const std::uint8_t> bytes,
        std::span<const std::uint8_t, 64> signature) const override {
        if (issuer != ServerID{44} || key != "issuer-key" || bytes.empty())
            return PlayerReconnectCredentialStatus::UnknownOrRevokedKey;
        for (auto byte : signature)
            if (byte != 0xa5) return PlayerReconnectCredentialStatus::InvalidSignature;
        return PlayerReconnectCredentialStatus::Valid;
    }
};
}

int main() {
    RegionAuthority authority;
    WorldRegionDirectory directory;
    check(directory.register_server({1}), "register source server");
    check(directory.register_server({2}), "register target server");
    RegionMigrationCoordinator migration(authority, directory);
    check(migration.assign_region({20}, {2}), "assign region to target");
    RegionRoutingBootstrap bootstrap(migration);
    RegionRoutingAdmissionGate admission(bootstrap, migration);
    InMemoryPlayerRegionAssignmentStore assignments;
    check(assignments.assign(9001, {20}), "assign player to region");
    PlayerReconnectResolver resolver(assignments, bootstrap, migration, admission);
    bootstrap.start();
    while (bootstrap.status().state == RegionRoutingBootstrapState::Reconciling)
        bootstrap.advance();
    check(bootstrap.status().ready(), "routing bootstrap ready");

    Peers source_identity, target_identity;
    source_identity.values.emplace(77, AuthenticatedServerPeer{77, {2}});
    target_identity.values.emplace(88, AuthenticatedServerPeer{88, {1}});
    Signer signer;
    Verifier verifier;
    std::vector<ServerControlFrame> wire_frames;
    PlayerReconnectControlV2SigningConfig signing;
    signing.issuer = {44};
    signing.key_id = "issuer-key";
    PlayerReconnectControlPlaneV2Adapter origin(
        {1}, source_identity, signer,
        [&](dwe::core::SessionId session, ServerControlFrame frame) {
            check(session == 77, "origin queues on authenticated target session");
            wire_frames.push_back(std::move(frame));
            return true;
        }, [] { return std::uint64_t{1000}; }, signing);

    std::vector<PlayerReconnectControlMessage> world_queue;
    std::vector<SignedPlayerReconnectCredential> credential_queue;
    PlayerReconnectControlPlaneDispatcher receiver(
        {2}, target_identity,
        [](dwe::core::SessionId, ServerControlFrame) { return true; },
        resolver, verifier, [] { return std::uint64_t{1005}; },
        [&](dwe::core::SessionId session, ServerID requester,
            const PlayerReconnectControlMessage& message,
            SignedPlayerReconnectCredential credential,
            const PlayerReconnectPlan& plan,
            std::chrono::steady_clock::time_point) {
            if (session != 88 || requester != ServerID{1} ||
                plan.status != PlayerReconnectStatus::LocalAuthority)
                return false;
            world_queue.push_back(message);
            credential_queue.push_back(std::move(credential));
            return true;
        });

    ControlPlaneServiceEvent peer_up;
    peer_up.kind = ControlPlaneServiceEventKind::PeerAuthenticated;
    peer_up.session = 88;
    peer_up.server = {1};
    check(receiver.consume(peer_up) == PlayerReconnectDispatchResult::PeerBound,
          "target binds authenticated source peer");

    PlayerReconnectControlMessage request;
    request.kind = PlayerReconnectControlKind::Request;
    request.request_id = 7001;
    request.player = 9001;
    request.region = {20};
    request.requester = {1};
    request.target = {2};
    request.ownership_epoch = 1;
    check(origin.send_request(77, request), "origin signs and sends DWRC v2 request");
    check(wire_frames.size() == 1, "exactly one outbound control frame");

    ControlPlaneServiceEvent received;
    received.kind = ControlPlaneServiceEventKind::FrameReceived;
    received.session = 88;
    received.frame = wire_frames.front();
    check(receiver.consume(received) == PlayerReconnectDispatchResult::RequestQueued,
          "target verifies and queues request from origin frame");
    check(world_queue.size() == 1 && credential_queue.size() == 1 &&
          world_queue.front().request_id == 7001 &&
          credential_queue.front().claims.audience == ServerID{2},
          "queued work preserves request and signed delegated credential");

    check(receiver.respond(88, request, PlayerReconnectControlKind::Accepted),
          "target emits acceptance only after host admission decision");
    check(wire_frames.size() == 1, "origin queue is independent from target response queue");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Two-server reconnect control integration: PASS\n";
    return failures ? 1 : 0;
}
