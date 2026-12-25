#pragma once

#include "dwe/world/AuthenticatedServerTransport.h"
#include "dwe/world/PlayerReconnectControlPlaneV2.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace dwe::world {

struct PlayerReconnectControlV2SigningConfig {
    ServerID issuer{};
    std::string key_id;
    std::uint64_t credential_lifetime_seconds{20};
    PlayerReconnectCredentialPolicy credential_policy{};
};

// Origin-side DWRC v2 sender. It binds the signed assertion to the live mTLS
// peer and request, then queues one bounded v2 frame. Signing is delegated to
// a host-provided protected-key implementation; no private key is stored here.
class PlayerReconnectControlPlaneV2Adapter {
public:
    using QueueFn = std::function<bool(dwe::core::SessionId, ServerControlFrame)>;
    using UnixClockFn = std::function<std::uint64_t()>;

    PlayerReconnectControlPlaneV2Adapter(
        ServerID local_server,
        const IAuthenticatedServerTransport& identity_source,
        const IPlayerReconnectCredentialSigner& signer,
        QueueFn queue,
        UnixClockFn unix_clock,
        PlayerReconnectControlV2SigningConfig signing)
        : local_server_(local_server), identity_source_(identity_source),
          signer_(signer), queue_(std::move(queue)),
          unix_clock_(std::move(unix_clock)), signing_(std::move(signing)) {}

    bool send_request(dwe::core::SessionId session,
                      const PlayerReconnectControlMessage& message,
                      const PlayerReconnectControlV2Limits& limits = {}) const {
        const auto peer = live_peer(session);
        if (!peer || !queue_ || !unix_clock_ ||
            message.kind != PlayerReconnectControlKind::Request ||
            message.reason != 0 || message.requester != local_server_ ||
            message.target != peer->server || !message.request_id ||
            !message.player || !message.region || !message.ownership_epoch ||
            !signing_.issuer || signing_.key_id.empty() ||
            signing_.credential_lifetime_seconds == 0 ||
            signing_.credential_lifetime_seconds >
                signing_.credential_policy.max_lifetime_seconds ||
            signing_.credential_policy.max_lifetime_seconds == 0 ||
            signing_.credential_policy.max_key_id_bytes == 0 ||
            signing_.key_id.size() >
                signing_.credential_policy.max_key_id_bytes ||
            !player_reconnect_credential_detail::valid_key_id(
                signing_.key_id, signing_.credential_policy.max_key_id_bytes))
            return false;

        const auto now = unix_clock_();
        if (!now || signing_.credential_lifetime_seconds >
                std::numeric_limits<std::uint64_t>::max() - now)
            return false;

        PlayerReconnectControlEnvelopeV2 envelope;
        envelope.message = message;
        envelope.credential.claims = {
            signing_.issuer, signing_.key_id, message.player, message.target,
            message.requester, message.region, message.request_id,
            message.ownership_epoch, now,
            now + signing_.credential_lifetime_seconds
        };
        const auto signing_bytes = player_reconnect_credential_signing_bytes(
            envelope.credential.claims, signing_.credential_policy);
        if (!signing_bytes ||
            !signer_.sign(envelope.credential.claims,
                          envelope.credential.signature))
            return false;

        const auto payload = PlayerReconnectControlCodecV2::encode(envelope, limits);
        if (!payload) return false;
        return queue_(session, ServerControlFrame{
            ServerControlFrameKind::Reconnect, *payload});
    }

private:
    std::optional<AuthenticatedServerPeer> live_peer(
        dwe::core::SessionId session) const {
        if (!local_server_ || !session) return std::nullopt;
        const auto peer = identity_source_.authenticated_peer(session);
        if (!peer || peer->session != session || !peer->server ||
            peer->server == local_server_) return std::nullopt;
        return peer;
    }

    ServerID local_server_{};
    const IAuthenticatedServerTransport& identity_source_;
    const IPlayerReconnectCredentialSigner& signer_;
    QueueFn queue_;
    UnixClockFn unix_clock_;
    PlayerReconnectControlV2SigningConfig signing_;
};

} // namespace dwe::world
