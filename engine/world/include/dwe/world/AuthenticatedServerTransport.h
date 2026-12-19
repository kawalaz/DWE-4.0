#pragma once

#include "dwe/core/Packet.h"
#include "dwe/world/WorldReplication.h"

#include <optional>

namespace dwe::world {

// Identity asserted by a transport only after it has completed mutual authentication.
// Implementations must not derive this value from a DWHT ServerID field, IP address,
// player login, or an unauthenticated application message.
struct AuthenticatedServerPeer {
    dwe::core::SessionId session{0};
    ServerID server{};
};

// Security adapter boundary for a vetted secure transport. ControlPlaneService implements
// this contract using identities established by its mTLS manager.
// A production implementation must return a peer only after validating the remote
// certificate chain against configured trust roots, checking the server identity binding
// (for example a URI SAN mapped to ServerID), enforcing the intended client-auth usage,
// and applying the deployment's expiry/revocation/rotation policy.
//
// The current DWEP UDP Server does NOT implement this interface. Returning nullopt is the
// required fail-closed behavior when the transport cannot prove a server identity.
class IAuthenticatedServerTransport {
public:
    virtual ~IAuthenticatedServerTransport() = default;
    virtual std::optional<AuthenticatedServerPeer> authenticated_peer(
        dwe::core::SessionId session) const = 0;
};

} // namespace dwe::world
