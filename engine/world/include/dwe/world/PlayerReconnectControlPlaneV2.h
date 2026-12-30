#pragma once

#include "dwe/world/PlayerReconnectCredential.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace dwe::world {

struct PlayerReconnectControlEnvelopeV2 {
    PlayerReconnectControlMessage message;
    SignedPlayerReconnectCredential credential;
};

struct PlayerReconnectControlV2Limits {
    std::size_t max_frame_bytes{512};
    PlayerReconnectCredentialPolicy credential_policy{};
};

namespace player_reconnect_control_v2_detail {
inline constexpr std::uint32_t kMagic = 0x44575243; // DWRC
inline constexpr std::uint8_t kVersion = 2;
inline constexpr std::size_t kBaseFrameBytes = 60;
inline constexpr std::size_t kCredentialFixedBytes = 1 + 9 * 8 + 64;

inline void put_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(value >> shift));
}
inline bool get_u64(std::span<const std::uint8_t> in, std::size_t& offset,
                    std::uint64_t& value) {
    if (offset > in.size() || in.size() - offset < 8) return false;
    value = 0;
    for (int i = 0; i < 8; ++i) value = (value << 8) | in[offset++];
    return true;
}
inline void put_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 24));
    out.push_back(static_cast<std::uint8_t>(value >> 16));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value));
}
inline bool get_u32(std::span<const std::uint8_t> in, std::size_t& offset,
                    std::uint32_t& value) {
    if (offset > in.size() || in.size() - offset < 4) return false;
    value = (std::uint32_t(in[offset]) << 24) |
            (std::uint32_t(in[offset + 1]) << 16) |
            (std::uint32_t(in[offset + 2]) << 8) |
            std::uint32_t(in[offset + 3]);
    offset += 4;
    return true;
}
inline bool same_request(const PlayerReconnectCredentialClaims& claims,
                         const PlayerReconnectControlMessage& message) {
    return claims.player == message.player && claims.audience == message.target &&
           claims.requester == message.requester && claims.region == message.region &&
           claims.request_id == message.request_id &&
           claims.ownership_epoch == message.ownership_epoch;
}
} // namespace player_reconnect_control_v2_detail

// DWRC v2 carries a signed delegated end-player assertion. V1 remains unchanged;
// callers must explicitly select this codec and must not downgrade failed v2
// verification to the unsigned v1 path.
class PlayerReconnectControlCodecV2 {
public:
    static std::optional<std::vector<std::uint8_t>> encode(
        const PlayerReconnectControlEnvelopeV2& envelope,
        const PlayerReconnectControlV2Limits& limits = {}) {
        using namespace player_reconnect_control_v2_detail;
        const auto& message = envelope.message;
        const auto& credential = envelope.credential;
        const auto key_size = credential.claims.key_id.size();
        if (message.kind != PlayerReconnectControlKind::Request ||
            message.reason != 0 || !message.request_id || !message.player ||
            !message.region || !message.requester || !message.target ||
            message.requester == message.target || !message.ownership_epoch ||
            key_size == 0 || key_size > limits.credential_policy.max_key_id_bytes ||
            key_size > 255 ||
            !same_request(credential.claims, message) ||
            !player_reconnect_credential_signing_bytes(
                credential.claims, limits.credential_policy))
            return std::nullopt;

        const auto frame_size = kBaseFrameBytes + kCredentialFixedBytes + key_size;
        if (limits.max_frame_bytes < kBaseFrameBytes ||
            limits.max_frame_bytes > dwe::core::kMaxChannelDataSize ||
            frame_size > limits.max_frame_bytes)
            return std::nullopt;

        std::vector<std::uint8_t> out;
        out.reserve(frame_size);
        put_u32(out, kMagic);
        out.push_back(kVersion);
        out.push_back(static_cast<std::uint8_t>(message.kind));
        out.push_back(0);
        out.push_back(0);
        put_u64(out, message.request_id);
        put_u64(out, message.player);
        put_u64(out, message.region.value);
        put_u64(out, message.requester.value);
        put_u64(out, message.target.value);
        put_u64(out, message.ownership_epoch);
        out.insert(out.end(), {0, 0, 0, 0});

        out.push_back(static_cast<std::uint8_t>(key_size));
        out.insert(out.end(), credential.claims.key_id.begin(),
                   credential.claims.key_id.end());
        put_u64(out, credential.claims.issuer.value);
        put_u64(out, credential.claims.player);
        put_u64(out, credential.claims.audience.value);
        put_u64(out, credential.claims.requester.value);
        put_u64(out, credential.claims.region.value);
        put_u64(out, credential.claims.request_id);
        put_u64(out, credential.claims.ownership_epoch);
        put_u64(out, credential.claims.issued_at_unix);
        put_u64(out, credential.claims.expires_at_unix);
        out.insert(out.end(), credential.signature.begin(), credential.signature.end());
        return out;
    }

    static bool decode(std::span<const std::uint8_t> bytes,
                       PlayerReconnectControlEnvelopeV2& output,
                       const PlayerReconnectControlV2Limits& limits = {}) {
        using namespace player_reconnect_control_v2_detail;
        if (limits.max_frame_bytes < kBaseFrameBytes ||
            limits.max_frame_bytes > dwe::core::kMaxChannelDataSize ||
            bytes.size() < kBaseFrameBytes + kCredentialFixedBytes ||
            bytes.size() > limits.max_frame_bytes)
            return false;

        std::size_t offset = 0;
        std::uint32_t magic{};
        if (!get_u32(bytes, offset, magic) || magic != kMagic ||
            offset + 4 > bytes.size()) return false;
        const auto version = bytes[offset++];
        const auto raw_kind = bytes[offset++];
        const auto flags_a = bytes[offset++];
        const auto flags_b = bytes[offset++];
        if (version != kVersion ||
            raw_kind != static_cast<std::uint8_t>(PlayerReconnectControlKind::Request) ||
            flags_a || flags_b) return false;

        PlayerReconnectControlMessage message;
        message.kind = PlayerReconnectControlKind::Request;
        std::uint64_t player{}, region{}, requester{}, target{}, epoch{};
        if (!get_u64(bytes, offset, message.request_id) ||
            !get_u64(bytes, offset, player) || !get_u64(bytes, offset, region) ||
            !get_u64(bytes, offset, requester) || !get_u64(bytes, offset, target) ||
            !get_u64(bytes, offset, epoch) || offset + 4 > bytes.size())
            return false;
        message.player = player;
        message.region = {region};
        message.requester = {requester};
        message.target = {target};
        message.ownership_epoch = epoch;
        if (bytes[offset++] || bytes[offset++] || bytes[offset++] || bytes[offset++] ||
            !message.request_id || !message.player || !message.region ||
            !message.requester || !message.target ||
            message.requester == message.target || !message.ownership_epoch)
            return false;

        const auto key_size = bytes[offset++];
        if (key_size == 0 || key_size > limits.credential_policy.max_key_id_bytes ||
            offset > bytes.size() || bytes.size() - offset <
                static_cast<std::size_t>(key_size) + 9 * 8 + 64 ||
            bytes.size() != kBaseFrameBytes + kCredentialFixedBytes + key_size)
            return false;

        PlayerReconnectCredentialClaims claims;
        claims.key_id.assign(
            reinterpret_cast<const char*>(bytes.data() + offset), key_size);
        offset += key_size;
        std::uint64_t issuer{}, claim_player{}, audience{}, claim_requester{},
                      claim_region{}, request_id{}, claim_epoch{};
        if (!get_u64(bytes, offset, issuer) ||
            !get_u64(bytes, offset, claim_player) ||
            !get_u64(bytes, offset, audience) ||
            !get_u64(bytes, offset, claim_requester) ||
            !get_u64(bytes, offset, claim_region) ||
            !get_u64(bytes, offset, request_id) ||
            !get_u64(bytes, offset, claim_epoch) ||
            !get_u64(bytes, offset, claims.issued_at_unix) ||
            !get_u64(bytes, offset, claims.expires_at_unix) ||
            offset + 64 != bytes.size())
            return false;
        claims.issuer = {issuer};
        claims.player = claim_player;
        claims.audience = {audience};
        claims.requester = {claim_requester};
        claims.region = {claim_region};
        claims.request_id = request_id;
        claims.ownership_epoch = claim_epoch;
        if (!same_request(claims, message) ||
            !player_reconnect_credential_signing_bytes(
                claims, limits.credential_policy))
            return false;

        SignedPlayerReconnectCredential credential;
        credential.claims = std::move(claims);
        std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(offset), 64,
                    credential.signature.begin());
        output = PlayerReconnectControlEnvelopeV2{
            std::move(message), std::move(credential)};
        return true;
    }
};

} // namespace dwe::world
