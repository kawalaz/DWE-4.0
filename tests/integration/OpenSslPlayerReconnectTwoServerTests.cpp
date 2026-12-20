#include "dwe/world/OpenSslPlayerReconnectCredentialCrypto.h"
#include "dwe/world/PlayerReconnectControlPlaneDispatcher.h"
#include "dwe/world/PlayerReconnectControlPlaneV2Adapter.h"
#include "dwe/world/PlayerReconnectWorldThreadAdmission.h"
#include "dwe/network/Authenticator.h"
#include "dwe/network/ClientConnection.h"
#include "dwe/network/Server.h"
#include "dwe/network/UdpTransport.h"
#include "dwe/world/RegionReplicationInterestRegistry.h"
#include "dwe/world/ReplicationSessionCoordinator.h"

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <array>
#include <memory>
#include <string>
#include <thread>

#include <algorithm>
#include <iostream>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace dwe::world;

namespace {
using KeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;

KeyPtr make_ed25519_key() {
    EVP_PKEY_CTX* raw = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
    if (!raw) return {nullptr, EVP_PKEY_free};
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(
        raw, EVP_PKEY_CTX_free);
    EVP_PKEY* key = nullptr;
    if (EVP_PKEY_keygen_init(context.get()) != 1 ||
        EVP_PKEY_keygen(context.get(), &key) != 1)
        return {nullptr, EVP_PKEY_free};
    return {key, EVP_PKEY_free};
}

std::string private_key_pem(EVP_PKEY* key) {
    BIO* raw = BIO_new(BIO_s_mem());
    if (!raw) return {};
    BioPtr bio(raw, BIO_free);
    if (PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0,
                                 nullptr, nullptr) != 1) return {};
    char* data = nullptr;
    const auto size = BIO_get_mem_data(bio.get(), &data);
    return size > 0 && data
        ? std::string(data, static_cast<std::size_t>(size)) : std::string{};
}

std::array<std::uint8_t, 32> public_key_bytes(EVP_PKEY* key) {
    std::array<std::uint8_t, 32> bytes{};
    std::size_t size = bytes.size();
    if (EVP_PKEY_get_raw_public_key(key, bytes.data(), &size) != 1 ||
        size != bytes.size()) bytes.fill(0);
    return bytes;
}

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
    auto issuer_key = make_ed25519_key();
    const auto issuer_pem = issuer_key ? private_key_pem(issuer_key.get()) : std::string{};
    const auto issuer_public = issuer_key
        ? public_key_bytes(issuer_key.get()) : std::array<std::uint8_t, 32>{};
    std::string crypto_error;
    auto signer = OpenSslPlayerReconnectCredentialSigner::from_private_key_pem(
        issuer_pem, ServerID{44}, "issuer-key", &crypto_error);
    if (!issuer_key || issuer_pem.empty() || !signer) {
        std::cerr << "FAIL: create real Ed25519 signer: " << crypto_error << '\n';
        return 1;
    }
    OpenSslPlayerReconnectCredentialKeyring verifier(4);
    check(verifier.add_public_key(ServerID{44}, "issuer-key", issuer_public, 900, 1100),
          "target provisions issuer public key in its local keyring");
    std::vector<ServerControlFrame> wire_frames;
    PlayerReconnectControlV2SigningConfig signing;
    signing.issuer = {44};
    signing.key_id = "issuer-key";
    PlayerReconnectControlPlaneV2Adapter origin(
        {1}, source_identity, *signer,
        [&](dwe::core::SessionId session, ServerControlFrame frame) {
            check(session == 77, "origin queues on authenticated target session");
            wire_frames.push_back(std::move(frame));
            return true;
        }, [] { return std::uint64_t{1000}; }, signing);

    std::vector<PlayerReconnectControlMessage> world_queue;
    std::vector<SignedPlayerReconnectCredential> credential_queue;
    std::vector<ServerControlFrame> target_response_frames;
    PlayerReconnectControlPlaneDispatcher receiver(
        {2}, target_identity,
        [&](dwe::core::SessionId session, ServerControlFrame frame) {
            check(session == 88, "target queues response on authenticated source session");
            target_response_frames.push_back(std::move(frame));
            return true;
        },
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
    auto invalid_signature_frame = received.frame;
    invalid_signature_frame.payload.back() ^= 0x01;
    received.frame = invalid_signature_frame;
    check(receiver.consume(received) == PlayerReconnectDispatchResult::RequestRejected &&
          world_queue.empty(),
          "target dispatcher rejects a modified real Ed25519 signature before queueing");
    received.frame = wire_frames.front();
    check(receiver.consume(received) == PlayerReconnectDispatchResult::RequestQueued,
          "target verifies and queues request from origin frame");
    check(world_queue.size() == 1 && credential_queue.size() == 1 &&
          world_queue.front().request_id == 7001 &&
          credential_queue.front().claims.audience == ServerID{2},
          "queued work preserves request and signed delegated credential");

    // Exercise the queued work on the target's serialized world-thread admission
    // path using a distinct authenticated gameplay connection. The control-plane
    // session (88) is never passed to replication registration.
    dwe::network::ServerConfig gameplay_server_config;
    gameplay_server_config.port = 0;
    gameplay_server_config.receive_timeout_ms = 0;
    gameplay_server_config.echo = false;
    gameplay_server_config.connection.rate =
        dwe::network::RateLimitConfig::unlimited();
    const std::vector<std::uint8_t> gameplay_secret{
        0x31, 0x72, 0x19, 0xA4, 0x5C, 0xE8, 0x02, 0xD1,
        0x93, 0x47, 0xB6, 0x28, 0xFA, 0x60, 0x0D, 0x85};
    dwe::network::TokenAuthenticator::Config gameplay_auth_config;
    gameplay_auth_config.secret = gameplay_secret;
    gameplay_auth_config.unix_time = [] { return std::uint64_t{1000}; };
    gameplay_server_config.connection.security.authenticator =
        std::make_shared<dwe::network::TokenAuthenticator>(
            std::move(gameplay_auth_config));
    auto gameplay_server_transport = std::make_unique<dwe::network::UdpTransport>();
    dwe::network::Server gameplay_server(
        std::move(gameplay_server_transport), gameplay_server_config);
    std::string gameplay_error;
    check(gameplay_server.start(&gameplay_error),
          "target gameplay server starts independently of control plane");

    dwe::network::UdpTransport gameplay_client_transport;
    check(gameplay_client_transport.open(0, &gameplay_error),
          "fresh gameplay client transport opens");
    dwe::network::ClientConfig gameplay_client_config;
    gameplay_client_config.host = "127.0.0.1";
    gameplay_client_config.port = gameplay_server.port();
    gameplay_client_config.credentials =
        dwe::network::TokenAuthenticator::issue(gameplay_secret, 9001, 2000, 1);
    dwe::network::ClientConnection gameplay_client(
        gameplay_client_transport, gameplay_client_config);
    gameplay_client.connect();
    const auto gameplay_connect_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (!gameplay_client.connected() &&
           std::chrono::steady_clock::now() < gameplay_connect_deadline) {
        gameplay_server.poll();
        gameplay_client.update();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(gameplay_client.connected() && gameplay_client.player_id() == request.player,
          "fresh gameplay connection authenticates the requested stable PlayerId");

    dwe::world::ReplicationManager replication_manager;
    dwe::world::EntityRegistry entity_registry;
    dwe::world::SpatialHashGrid spatial_grid;
    const auto world_entity = entity_registry.create(
        dwe::world::EntityType::Actor, {1}, {1}, {10, 0, 0});
    spatial_grid.upsert(world_entity, {10, 0, 0});
    dwe::world::ReplicationSessionCoordinator replication(
        gameplay_server, replication_manager, entity_registry, spatial_grid);
    dwe::world::RegionReplicationInterestRegistry interests;
    constexpr dwe::world::ClientID gameplay_client_id{501};
    int retired_bindings = 0;
    bool revoked_during_provision = false;
    dwe::world::PlayerReconnectWorldThreadAdmission world_admission(
        {2}, resolver, admission, replication, interests,
        [&](const PlayerReconnectControlMessage& queued_request,
            dwe::world::PlayerReconnectGameplayBinding& binding) {
            if (!gameplay_client.connected() ||
                gameplay_client.player_id() != queued_request.player)
                return dwe::world::PlayerReconnectProvisionStatus::Unauthorized;
            if (queued_request.request_id == 7002)
                revoked_during_provision =
                    verifier.revoke(ServerID{44}, "issuer-key");
            binding = {gameplay_client_id, gameplay_client.session_id(),
                       {0, 0, 0}, 500};
            return dwe::world::PlayerReconnectProvisionStatus::Ready;
        },
        [&](const dwe::world::PlayerReconnectGameplayBinding&) { ++retired_bindings; },
        verifier, [] { return std::uint64_t{1005}; });
    const auto admission_result = world_admission.admit(
        world_queue.front(), credential_queue.front(),
        dwe::world::PlayerReconnectWorldThreadAdmission::Clock::now() +
            std::chrono::seconds(5));
    check(admission_result ==
              dwe::world::PlayerReconnectAdmissionStatus::Accepted,
          "target admits queued signed request on the world thread");
    check(replication.client_count() == 1 &&
          interests.client_count(RegionID{20}) == 1,
          "fresh gameplay session is registered in replication and region interest");
    check(gameplay_client.session_id() != 88,
          "mTLS control-plane session is not reused as gameplay session");

    check(receiver.respond(88, request, PlayerReconnectControlKind::Accepted),
          "target emits acceptance only after successful world-thread admission");
    PlayerReconnectControlMessage accepted_response;
    check(target_response_frames.size() == 1 &&
          target_response_frames.front().kind == ServerControlFrameKind::Reconnect &&
          PlayerReconnectControlCodec::decode(
              target_response_frames.front().payload, accepted_response) &&
          accepted_response.kind == PlayerReconnectControlKind::Accepted &&
          accepted_response.request_id == request.request_id &&
          accepted_response.player == request.player &&
          accepted_response.requester == request.requester &&
          accepted_response.target == request.target &&
          accepted_response.ownership_epoch == request.ownership_epoch,
          "origin receives a matching Accepted response after world-thread admission");
    check(wire_frames.size() == 1,
          "target response is captured separately from the origin's outbound request queue");

    check(world_admission.remove(request.player) && retired_bindings == 1,
          "world-thread cleanup retires the admitted gameplay binding");

    // Queue a valid request first, then revoke its issuer before the world
    // thread consumes it. Dispatcher verification alone must not authorize admission.
    auto revoked_request = request;
    revoked_request.request_id = 7002;
    check(origin.send_request(77, revoked_request),
          "origin signs a second request before key revocation");
    received.frame = wire_frames.back();
    check(receiver.consume(received) == PlayerReconnectDispatchResult::RequestQueued &&
          world_queue.size() == 2 && credential_queue.size() == 2,
          "target dispatcher queues the second valid signed request");

    // Revocation is triggered from the provision callback below, after the
    // world's initial credential check but before its post-provision re-check.
    const auto revoked_admission = world_admission.admit(
        world_queue.back(), credential_queue.back(),
        PlayerReconnectWorldThreadAdmission::Clock::now() +
            std::chrono::seconds(5));
    check(revoked_during_provision,
          "issuer key is revoked after initial world-thread verification during provisioning");
    check(revoked_admission ==
              PlayerReconnectAdmissionStatus::CredentialRejected &&
          replication.client_count() == 0 &&
          interests.client_count(RegionID{20}) == 0 &&
          world_admission.active_count() == 0,
          "world thread re-verifies and rejects a queued credential revoked after dispatch");
    check(retired_bindings == 2,
          "world thread retires the provisioned gameplay binding when re-verification fails");

    auto post_revocation_request = request;
    post_revocation_request.request_id = 7003;
    check(origin.send_request(77, post_revocation_request),
          "origin can still produce a signed request after local key revocation");
    received.frame = wire_frames.back();
    check(receiver.consume(received) == PlayerReconnectDispatchResult::RequestRejected &&
          world_queue.size() == 2 && credential_queue.size() == 2,
          "target dispatcher rejects new credentials signed by the revoked key");
    gameplay_client.disconnect();
    const auto gameplay_close_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (gameplay_client.state() != dwe::network::ClientState::Closed &&
           std::chrono::steady_clock::now() < gameplay_close_deadline) {
        gameplay_server.poll();
        gameplay_client.update();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Two-server reconnect control integration: PASS\n";
    return failures ? 1 : 0;
}
