#pragma once

#include "dwe/world/PlayerReconnectCredential.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace dwe::world {

// Owns one issuer's Ed25519 private key. The key is loaded from PEM and is never
// exposed or exported by this API. Keep the PEM in a host-managed secret store.
class OpenSslPlayerReconnectCredentialSigner final
    : public IPlayerReconnectCredentialSigner {
public:
    static std::unique_ptr<OpenSslPlayerReconnectCredentialSigner>
    from_private_key_pem(std::string_view pem, ServerID issuer,
                         std::string key_id, std::string* error = nullptr);

    ~OpenSslPlayerReconnectCredentialSigner() override;
    OpenSslPlayerReconnectCredentialSigner(
        OpenSslPlayerReconnectCredentialSigner&&) noexcept;
    OpenSslPlayerReconnectCredentialSigner& operator=(
        OpenSslPlayerReconnectCredentialSigner&&) noexcept;

    OpenSslPlayerReconnectCredentialSigner(
        const OpenSslPlayerReconnectCredentialSigner&) = delete;
    OpenSslPlayerReconnectCredentialSigner& operator=(
        const OpenSslPlayerReconnectCredentialSigner&) = delete;

    bool sign(const PlayerReconnectCredentialClaims& claims,
              std::span<std::uint8_t, 64> signature) const override;

private:
    struct Impl;
    explicit OpenSslPlayerReconnectCredentialSigner(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Bounded, local trust store. Each entry is keyed by the exact (issuer, key_id)
// pair; credentials never supply or install public keys. Rotation is add-new,
// distribute-new-public-key, then revoke-old-key. Revocation is irreversible.
class OpenSslPlayerReconnectCredentialKeyring final
    : public IPlayerReconnectCredentialVerifier {
public:
    explicit OpenSslPlayerReconnectCredentialKeyring(std::size_t max_entries = 256);
    ~OpenSslPlayerReconnectCredentialKeyring() override;

    OpenSslPlayerReconnectCredentialKeyring(
        const OpenSslPlayerReconnectCredentialKeyring&) = delete;
    OpenSslPlayerReconnectCredentialKeyring& operator=(
        const OpenSslPlayerReconnectCredentialKeyring&) = delete;

    bool add_public_key(ServerID issuer, std::string key_id,
                        std::span<const std::uint8_t, 32> public_key,
                        std::uint64_t not_before_unix = 0,
                        std::uint64_t not_after_unix = UINT64_MAX);

    bool revoke(ServerID issuer, std::string_view key_id);
    std::size_t size() const;

    PlayerReconnectCredentialStatus verify_signature(
        ServerID issuer, std::string_view key_id,
        std::span<const std::uint8_t> signing_bytes,
        std::span<const std::uint8_t, 64> signature) const override;

    // Deterministic-time entry point for tests and hosts with a trusted clock.
    PlayerReconnectCredentialStatus verify_signature_at(
        ServerID issuer, std::string_view key_id,
        std::span<const std::uint8_t> signing_bytes,
        std::span<const std::uint8_t, 64> signature,
        std::uint64_t now_unix) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace dwe::world
