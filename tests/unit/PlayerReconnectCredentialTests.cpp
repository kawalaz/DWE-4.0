#include "dwe/world/PlayerReconnectCredential.h"
#include "dwe/world/PlayerReconnectWorldThreadAdmission.h"

#include <iostream>

using namespace dwe::world;

class TestCredentialVerifier final : public IPlayerReconnectCredentialVerifier {
public:
    PlayerReconnectCredentialStatus verify_signature(
        ServerID issuer, std::string_view key_id,
        std::span<const std::uint8_t> bytes,
        std::span<const std::uint8_t, 64> signature) const override {
        if (issuer != ServerID{44} || key_id != "issuer-key" || bytes.empty())
            return PlayerReconnectCredentialStatus::UnknownOrRevokedKey;
        for (const auto value : signature)
            if (value != 0xa5) return PlayerReconnectCredentialStatus::InvalidSignature;
        return PlayerReconnectCredentialStatus::Valid;
    }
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
    request.requester = {12};
    request.target = {22};
    request.ownership_epoch = 8;

    SignedPlayerReconnectCredential credential;
    credential.claims = {ServerID{44}, "issuer-key", 9001, ServerID{22}, ServerID{12},
                         RegionID{700}, 501, 8, 1000, 1020};
    credential.signature.fill(0xa5);

    TestCredentialVerifier verifier;
    check(verify_player_reconnect_credential(credential, request, 1010, verifier) ==
          PlayerReconnectCredentialStatus::Valid,
          "accept a correctly scoped, short-lived delegated credential");

    const auto canonical = player_reconnect_credential_signing_bytes(credential.claims);
    check(canonical.has_value() && canonical->size() > 64,
          "produce canonical domain-separated signing bytes");

    auto altered = credential;
    altered.claims.player = 9002;
    check(verify_player_reconnect_credential(altered, request, 1010, verifier) ==
          PlayerReconnectCredentialStatus::RequestMismatch,
          "bind credential to the exact stable player identity");

    altered = credential;
    altered.claims.audience = {23};
    check(verify_player_reconnect_credential(altered, request, 1010, verifier) ==
          PlayerReconnectCredentialStatus::RequestMismatch,
          "bind credential to the target server audience");

    altered = credential;
    altered.claims.requester = {13};
    check(verify_player_reconnect_credential(altered, request, 1010, verifier) ==
          PlayerReconnectCredentialStatus::RequestMismatch,
          "bind credential to the authenticated requesting server");

    altered = credential;
    altered.claims.region = {701};
    check(verify_player_reconnect_credential(altered, request, 1010, verifier) ==
          PlayerReconnectCredentialStatus::RequestMismatch,
          "bind credential to the requested region");

    check(verify_player_reconnect_credential(credential, request, 1020, verifier) ==
          PlayerReconnectCredentialStatus::Expired,
          "reject credential at its exclusive expiry boundary");

    check(verify_player_reconnect_credential(credential, request, 1031, verifier) ==
          PlayerReconnectCredentialStatus::Expired,
          "reject expired credential");

    altered = credential;
    altered.claims.expires_at_unix = 1100;
    check(verify_player_reconnect_credential(altered, request, 1010, verifier) ==
          PlayerReconnectCredentialStatus::LifetimeExceeded,
          "reject credentials whose lifetime exceeds policy");

    altered = credential;
    altered.claims.issued_at_unix = 1010;
    altered.claims.expires_at_unix = 1030;
    check(verify_player_reconnect_credential(altered, request, 1000, verifier) ==
          PlayerReconnectCredentialStatus::NotYetValid,
          "reject credentials issued beyond allowed clock skew");

    altered = credential;
    altered.claims.key_id = "bad key";
    check(verify_player_reconnect_credential(altered, request, 1010, verifier) ==
          PlayerReconnectCredentialStatus::InvalidStructure,
          "reject malformed key identifiers");

    altered = credential;
    altered.signature[0] = 0;
    check(verify_player_reconnect_credential(altered, request, 1010, verifier) ==
          PlayerReconnectCredentialStatus::InvalidSignature,
          "propagate signature verification failure");

    altered = credential;
    altered.claims.request_id++;
    check(verify_player_reconnect_credential(altered, request, 1010, verifier) ==
          PlayerReconnectCredentialStatus::RequestMismatch,
          "bind credential to the reconnect idempotency key");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Player reconnect credential tests: PASS\n";
    return failures ? 1 : 0;
}
