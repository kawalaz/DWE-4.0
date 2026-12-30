#include "dwe/world/OpenSslPlayerReconnectCredentialCrypto.h"
#include "dwe/world/PlayerReconnectControlPlaneV2Adapter.h"

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <array>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

using namespace dwe::world;

namespace {
using KeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;

KeyPtr make_key() {
    EVP_PKEY_CTX* raw = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
    if (!raw) return {nullptr, EVP_PKEY_free};
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(raw, EVP_PKEY_CTX_free);
    EVP_PKEY* key = nullptr;
    if (EVP_PKEY_keygen_init(ctx.get()) != 1 || EVP_PKEY_keygen(ctx.get(), &key) != 1)
        return {nullptr, EVP_PKEY_free};
    return {key, EVP_PKEY_free};
}

std::string private_pem(EVP_PKEY* key) {
    BIO* raw = BIO_new(BIO_s_mem());
    if (!raw) return {};
    BioPtr bio(raw, BIO_free);
    if (PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr) != 1)
        return {};
    char* data = nullptr;
    const auto length = BIO_get_mem_data(bio.get(), &data);
    return length > 0 && data ? std::string(data, static_cast<std::size_t>(length)) : std::string{};
}

std::array<std::uint8_t, 32> public_raw(EVP_PKEY* key) {
    std::array<std::uint8_t, 32> result{};
    std::size_t length = result.size();
    if (EVP_PKEY_get_raw_public_key(key, result.data(), &length) != 1 ||
        length != result.size()) result.fill(0);
    return result;
}

class PeerSource final : public IAuthenticatedServerTransport {
public:
    std::optional<AuthenticatedServerPeer> authenticated_peer(
        dwe::core::SessionId session) const override {
        const auto it = peers.find(session);
        return it == peers.end() ? std::nullopt
            : std::optional<AuthenticatedServerPeer>{it->second};
    }
    std::unordered_map<dwe::core::SessionId, AuthenticatedServerPeer> peers;
};
}

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    auto key = make_key();
    const auto pem = key ? private_pem(key.get()) : std::string{};
    const auto pub = key ? public_raw(key.get()) : std::array<std::uint8_t, 32>{};
    std::string error;
    auto signer = OpenSslPlayerReconnectCredentialSigner::from_private_key_pem(
        pem, ServerID{44}, "issuer-key", &error);
    check(key && !pem.empty() && signer, "create a real Ed25519 issuer signer");

    OpenSslPlayerReconnectCredentialKeyring keyring(4);
    check(keyring.add_public_key(ServerID{44}, "issuer-key", pub, 900, 1100),
          "provision only the issuer public key on the receiving server");

    PeerSource peers;
    peers.peers.emplace(77, AuthenticatedServerPeer{77, ServerID{22}});
    std::vector<ServerControlFrame> outbound;
    PlayerReconnectControlV2SigningConfig signing;
    signing.issuer = {44};
    signing.key_id = "issuer-key";
    PlayerReconnectControlPlaneV2Adapter origin(
        ServerID{12}, peers, *signer,
        [&](dwe::core::SessionId session, ServerControlFrame frame) {
            if (session != 77) return false;
            outbound.push_back(std::move(frame));
            return true;
        },
        [] { return std::uint64_t{1000}; }, signing);

    PlayerReconnectControlMessage request;
    request.kind = PlayerReconnectControlKind::Request;
    request.request_id = 7001;
    request.player = 9001;
    request.region = {20};
    request.requester = {12};
    request.target = {22};
    request.ownership_epoch = 8;
    check(origin.send_request(77, request),
          "origin adapter signs and sends a v2 reconnect request");
    check(outbound.size() == 1 &&
          outbound.front().kind == ServerControlFrameKind::Reconnect,
          "one reconnect control frame is queued");

    PlayerReconnectControlEnvelopeV2 decoded;
    check(!outbound.empty() &&
          PlayerReconnectControlCodecV2::decode(outbound.front().payload, decoded),
          "receiver decodes the signed v2 wire envelope");
    if (!outbound.empty() &&
        PlayerReconnectControlCodecV2::decode(outbound.front().payload, decoded)) {
        check(verify_player_reconnect_credential(
                  decoded.credential, decoded.message, 1005, keyring) ==
                  PlayerReconnectCredentialStatus::Valid,
              "receiver validates the real signature through its issuer keyring");

        auto tampered = outbound.front().payload;
        tampered.back() ^= 0x01;
        PlayerReconnectControlEnvelopeV2 altered_signature;
        check(PlayerReconnectControlCodecV2::decode(tampered, altered_signature) &&
              verify_player_reconnect_credential(
                  altered_signature.credential, altered_signature.message, 1005, keyring) ==
                  PlayerReconnectCredentialStatus::InvalidSignature,
              "wire-level signature modification is rejected");

        tampered = outbound.front().payload;
        // The issuer field follows the key id and is included in signed bytes.
        const std::size_t issuer_offset = 60 + 1 + decoded.credential.claims.key_id.size();
        tampered[issuer_offset + 7] ^= 0x01;
        PlayerReconnectControlEnvelopeV2 altered_issuer;
        check(PlayerReconnectControlCodecV2::decode(tampered, altered_issuer) &&
              verify_player_reconnect_credential(
                  altered_issuer.credential, altered_issuer.message, 1005, keyring) ==
                  PlayerReconnectCredentialStatus::UnknownOrRevokedKey,
              "changing the claimed issuer cannot select another trusted identity");

        tampered = outbound.front().payload;
        // The player is the first 64-bit field in the credential claims.
        const std::size_t player_offset = issuer_offset + 8;
        tampered[player_offset + 7] ^= 0x01;
        PlayerReconnectControlEnvelopeV2 altered_player;
        check(!PlayerReconnectControlCodecV2::decode(tampered, altered_player),
              "wire codec rejects claims that no longer match the request");
    }

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "OpenSSL reconnect v2 wire integration: PASS\n";
    return failures ? 1 : 0;
}
