#pragma once

#include "dwe/world/PlayerReconnectControlPlaneAdapter.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dwe::world {

struct PlayerReconnectCredentialClaims {
    // The signing authority is resolved through a trusted, rotatable key registry.
    ServerID issuer{};
    std::string key_id;
    dwe::network::PlayerId player{0};
    ServerID audience{};
    ServerID requester{};
    RegionID region{};
    std::uint64_t request_id{0};
    std::uint64_t ownership_epoch{0};
    std::uint64_t issued_at_unix{0};
    std::uint64_t expires_at_unix{0};
};

// The signature is Ed25519-sized. The implementation that verifies it is supplied by
// the host and must use a vetted crypto provider plus a trusted key registry.
struct SignedPlayerReconnectCredential {
    PlayerReconnectCredentialClaims claims;
    std::array<std::uint8_t, 64> signature{};
};

struct PlayerReconnectCredentialPolicy {
    std::uint64_t max_lifetime_seconds{30};
    std::uint64_t allowed_clock_skew_seconds{3};
    std::size_t max_key_id_bytes{64};
};

enum class PlayerReconnectCredentialStatus : std::uint8_t {
    Valid,
    InvalidStructure,
    RequestMismatch,
    NotYetValid,
    Expired,
    LifetimeExceeded,
    UnknownOrRevokedKey,
    InvalidSignature
};

namespace player_reconnect_credential_detail {
inline constexpr std::string_view kDomain = "DWE player reconnect credential v1";

inline void append_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(value >> shift));
}

inline bool valid_key_id(std::string_view key_id, std::size_t maximum) {
    if (key_id.empty() || key_id.size() > maximum || maximum > 255) return false;
    for (const unsigned char ch : key_id) {
        if (ch < 0x21 || ch > 0x7e) return false;
    }
    return true;
}
} // namespace player_reconnect_credential_detail

// Canonical, domain-separated bytes that the issuer signs. The key id is included
// to prevent a signature from being reinterpreted under another key during rotation.
inline std::optional<std::vector<std::uint8_t>> player_reconnect_credential_signing_bytes(
    const PlayerReconnectCredentialClaims& claims,
    const PlayerReconnectCredentialPolicy& policy = {}) {
    using namespace player_reconnect_credential_detail;
    if (!claims.issuer || !claims.player || !claims.audience || !claims.requester || !claims.region ||
        !claims.request_id || !claims.ownership_epoch ||
        !claims.issued_at_unix || claims.expires_at_unix <= claims.issued_at_unix ||
        !valid_key_id(claims.key_id, policy.max_key_id_bytes))
        return std::nullopt;

    std::vector<std::uint8_t> bytes;
    bytes.reserve(kDomain.size() + 1 + 1 + claims.key_id.size() + 9 * 8);
    bytes.insert(bytes.end(), kDomain.begin(), kDomain.end());
    bytes.push_back(0);
    bytes.push_back(static_cast<std::uint8_t>(claims.key_id.size()));
    bytes.insert(bytes.end(), claims.key_id.begin(), claims.key_id.end());
    append_u64(bytes, claims.issuer.value);
    append_u64(bytes, claims.player);
    append_u64(bytes, claims.audience.value);
    append_u64(bytes, claims.requester.value);
    append_u64(bytes, claims.region.value);
    append_u64(bytes, claims.request_id);
    append_u64(bytes, claims.ownership_epoch);
    append_u64(bytes, claims.issued_at_unix);
    append_u64(bytes, claims.expires_at_unix);
    return bytes;
}


class IPlayerReconnectCredentialSigner {
public:
    virtual ~IPlayerReconnectCredentialSigner() = default;

    // Implement with a vetted signing provider and a protected issuer key.
    // Implementations must not perform network I/O; the caller invokes this on
    // the control-plane origin path, never on the world/simulation thread.
    virtual bool sign(const PlayerReconnectCredentialClaims& claims,
                      std::span<std::uint8_t, 64> signature) const = 0;
};

class IPlayerReconnectCredentialVerifier {
public:
    virtual ~IPlayerReconnectCredentialVerifier() = default;

    // Must fail closed for unknown, expired, disabled or revoked keys. Key lookup
    // and signature verification must be bounded and must not perform network I/O
    // on the world thread.
    virtual PlayerReconnectCredentialStatus verify_signature(
        ServerID issuer, std::string_view key_id,
        std::span<const std::uint8_t> signing_bytes,
        std::span<const std::uint8_t, 64> signature) const = 0;
};

inline PlayerReconnectCredentialStatus verify_player_reconnect_credential(
    const SignedPlayerReconnectCredential& credential,
    const PlayerReconnectControlMessage& request,
    std::uint64_t now_unix,
    const IPlayerReconnectCredentialVerifier& verifier,
    const PlayerReconnectCredentialPolicy& policy = {}) {
    const auto& claims = credential.claims;
    const auto signing_bytes = player_reconnect_credential_signing_bytes(claims, policy);
    if (!signing_bytes || policy.max_lifetime_seconds == 0 ||
        policy.max_key_id_bytes == 0)
        return PlayerReconnectCredentialStatus::InvalidStructure;

    if (request.kind != PlayerReconnectControlKind::Request ||
        claims.player != request.player || claims.audience != request.target ||
        claims.requester != request.requester || claims.region != request.region || claims.request_id != request.request_id ||
        claims.ownership_epoch != request.ownership_epoch)
        return PlayerReconnectCredentialStatus::RequestMismatch;

    if (claims.issued_at_unix > now_unix &&
        claims.issued_at_unix - now_unix > policy.allowed_clock_skew_seconds)
        return PlayerReconnectCredentialStatus::NotYetValid;
    if (claims.expires_at_unix <= now_unix)
        return PlayerReconnectCredentialStatus::Expired;
    if (claims.expires_at_unix - claims.issued_at_unix >
        policy.max_lifetime_seconds)
        return PlayerReconnectCredentialStatus::LifetimeExceeded;

    const auto signature_status = verifier.verify_signature(
        claims.issuer, claims.key_id, *signing_bytes, credential.signature);
    return signature_status == PlayerReconnectCredentialStatus::Valid
        ? PlayerReconnectCredentialStatus::Valid
        : signature_status;
}

} // namespace dwe::world
