#include "dwe/world/OpenSslPlayerReconnectCredentialCrypto.h"

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <array>
#include <atomic>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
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
    if (PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr) != 1)
        return {};
    char* data = nullptr;
    const long length = BIO_get_mem_data(bio.get(), &data);
    return length > 0 && data ? std::string(data, static_cast<std::size_t>(length))
                              : std::string{};
}

std::array<std::uint8_t, 32> public_key(EVP_PKEY* key) {
    std::array<std::uint8_t, 32> output{};
    std::size_t size = output.size();
    if (EVP_PKEY_get_raw_public_key(key, output.data(), &size) != 1 ||
        size != output.size()) output.fill(0);
    return output;
}
}

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    auto key = make_ed25519_key();
    const auto pem = key ? private_key_pem(key.get()) : std::string{};
    auto signer = OpenSslPlayerReconnectCredentialSigner::from_private_key_pem(
        pem, ServerID{44}, "issuer-key");
    const auto pub = key ? public_key(key.get()) : std::array<std::uint8_t, 32>{};
    check(key && !pem.empty() && signer, "create a real Ed25519 issuer signer from PEM");

    PlayerReconnectCredentialClaims claims{
        ServerID{44}, "issuer-key", 9001, ServerID{22}, ServerID{12},
        RegionID{700}, 501, 8, 1000, 1020
    };
    std::array<std::uint8_t, 64> signature{};
    check(signer && signer->sign(claims, signature),
          "sign canonical reconnect claims with Ed25519");
    check(signer && !signer->sign(
              PlayerReconnectCredentialClaims{ServerID{45}, "issuer-key", 9001,
                  ServerID{22}, ServerID{12}, RegionID{700}, 501, 8, 1000, 1020},
              signature),
          "refuse to sign for a different issuer identity");

    OpenSslPlayerReconnectCredentialKeyring keyring(2);
    check(keyring.add_public_key(ServerID{44}, "issuer-key", pub, 900, 1100),
          "register issuer public key with bounded validity");
    const auto bytes = player_reconnect_credential_signing_bytes(claims);
    check(bytes && keyring.verify_signature_at(
              ServerID{44}, "issuer-key", *bytes, signature, 1010) ==
              PlayerReconnectCredentialStatus::Valid,
          "verify real Ed25519 signature using issuer-scoped public key");
    check(bytes && keyring.verify_signature_at(
              ServerID{45}, "issuer-key", *bytes, signature, 1010) ==
              PlayerReconnectCredentialStatus::UnknownOrRevokedKey,
          "do not resolve a key registered to a different issuer");
    check(bytes && keyring.verify_signature_at(
              ServerID{44}, "unknown-key", *bytes, signature, 1010) ==
              PlayerReconnectCredentialStatus::UnknownOrRevokedKey,
          "reject unknown key identifiers");

    auto bad_signature = signature;
    bad_signature[0] ^= 0x80;
    check(bytes && keyring.verify_signature_at(
              ServerID{44}, "issuer-key", *bytes, bad_signature, 1010) ==
              PlayerReconnectCredentialStatus::InvalidSignature,
          "reject altered Ed25519 signature");
    auto changed_claims = claims;
    changed_claims.player++;
    const auto changed_bytes = player_reconnect_credential_signing_bytes(changed_claims);
    check(changed_bytes && keyring.verify_signature_at(
              ServerID{44}, "issuer-key", *changed_bytes, signature, 1010) ==
              PlayerReconnectCredentialStatus::InvalidSignature,
          "reject tampered signed claims");
    check(keyring.add_public_key(ServerID{44}, "next-key", pub, 1000, 1200),
          "allow overlapping key rotation");
    check(!keyring.add_public_key(ServerID{44}, "issuer-key", pub),
          "reject duplicate issuer and key identifier");
    check(bytes && keyring.verify_signature_at(
              ServerID{44}, "issuer-key", *bytes, signature, 899) ==
              PlayerReconnectCredentialStatus::UnknownOrRevokedKey &&
          keyring.verify_signature_at(
              ServerID{44}, "issuer-key", *bytes, signature, 1100) ==
              PlayerReconnectCredentialStatus::UnknownOrRevokedKey,
          "reject keys outside their validity interval");

    std::atomic<int> concurrent_failures{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 8; ++i) {
        readers.emplace_back([&] {
            for (int n = 0; n < 100; ++n) {
                if (!bytes || keyring.verify_signature_at(
                        ServerID{44}, "issuer-key", *bytes, signature, 1010) !=
                        PlayerReconnectCredentialStatus::Valid)
                    ++concurrent_failures;
            }
        });
    }
    for (auto& reader : readers) reader.join();
    check(concurrent_failures.load() == 0,
          "support concurrent bounded key lookup and signature verification");

    check(keyring.revoke(ServerID{44}, "issuer-key") &&
          bytes && keyring.verify_signature_at(
              ServerID{44}, "issuer-key", *bytes, signature, 1010) ==
              PlayerReconnectCredentialStatus::UnknownOrRevokedKey,
          "revoked issuer key immediately fails closed");
    check(!keyring.revoke(ServerID{44}, "issuer-key"),
          "revocation is idempotently rejected after first revocation");
    check(keyring.size() == 2 &&
          !keyring.add_public_key(ServerID{46}, "overflow", pub),
          "enforce keyring capacity");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "OpenSSL reconnect credential crypto tests: PASS\n";
    return failures ? 1 : 0;
}
