#pragma once

#include "dwe/core/Crypto.h"
#include "dwe/network/Endpoint.h"
#include "dwe/network/Time.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace dwe::network {

using PlayerId = std::uint64_t;  // 0 = anonymous
using AuthTicket = std::uint64_t;

// What the server knows about a client that is trying to log in. It is built only AFTER the client's
// address has been validated by the handshake cookie, so `endpoint` is not spoofed.
struct AuthRequest {
    NetworkEndpoint endpoint;
    std::uint64_t client_nonce{0};
    std::span<const std::uint8_t> credentials;  // valid only during the call; copy it if you need it later
};

struct AuthIdentity {
    PlayerId player_id{0};
    std::string display_name;
};

enum class AuthStatus {
    Accepted,
    Rejected,     // bad or expired credentials
    Unavailable,  // the login backend failed (distinct from a rejection, so a client may retry)
    Pending       // the answer will be delivered through poll()
};

struct AuthResult {
    AuthStatus status{AuthStatus::Rejected};
    AuthIdentity identity;  // meaningful when status == Accepted
};

// The seam between the network layer and whatever knows who a player is (a token service, Steam,
// Epic Online Services, a database). The server calls begin() once per handshake attempt. A backend
// that needs time (an HTTP call) returns Pending and later answers through poll(); the server keeps a
// bounded number of pending logins and gives up after a timeout, calling cancel().
//
// Implementations are called from the server thread and must not block for long.
class IAuthenticator {
public:
    virtual ~IAuthenticator() = default;
    virtual AuthResult begin(AuthTicket ticket, const AuthRequest& request, TimePoint now) = 0;
    virtual std::optional<AuthResult> poll(AuthTicket /*ticket*/, TimePoint /*now*/) { return std::nullopt; }
    virtual void cancel(AuthTicket /*ticket*/) {}
};

// Accepts everybody as an anonymous guest (player_id 0). This is what a server without an
// authenticator does; it exists so that the behaviour can also be chosen explicitly.
class AnonymousAuthenticator final : public IAuthenticator {
public:
    AuthResult begin(AuthTicket, const AuthRequest&, TimePoint) override {
        return {AuthStatus::Accepted, {}};
    }
};

// Reference implementation: short-lived signed bearer tokens minted by a login service that shares
// a secret with the game server.
//
//   token = version (1) | player_id (8) | expires_at_unix (8) | token_id (8) | tag (16)
//   tag   = HMAC-SHA-256(secret, "DWE token v1" | the 25 bytes before it)[0..16]
//
// Each token is accepted once (token_id is remembered until the token expires), so a token captured
// on the wire cannot start a second session. NOTE: credentials travel in the clear in a plain UDP
// handshake; a sniffer can still use a token before the legitimate client does. Keep the lifetime
// short, and prefer an encrypted transport (e.g. GameNetworkingSockets) for real credentials.
class TokenAuthenticator final : public IAuthenticator {
public:
    static constexpr std::size_t kTokenSize = 41;
    using UnixTimeFn = std::function<std::uint64_t()>;

    struct Config {
        std::vector<std::uint8_t> secret;
        bool single_use = true;
        std::size_t max_remembered_tokens = 100000;  // bound; when full of live tokens, new ones are refused
        UnixTimeFn unix_time;                        // default: system_clock seconds since 1970
    };
    struct Stats {
        std::uint64_t accepted = 0;
        std::uint64_t rejected_malformed = 0;
        std::uint64_t rejected_bad_tag = 0;
        std::uint64_t rejected_expired = 0;
        std::uint64_t rejected_reused = 0;
        std::uint64_t rejected_table_full = 0;
    };

    explicit TokenAuthenticator(Config config);
    AuthResult begin(AuthTicket ticket, const AuthRequest& request, TimePoint now) override;
    const Stats& stats() const { return stats_; }

    // What a login service does: mint a token for `player_id` valid until `expires_at_unix`.
    static std::vector<std::uint8_t> issue(std::span<const std::uint8_t> secret, PlayerId player_id,
                                           std::uint64_t expires_at_unix, std::uint64_t token_id);

private:
    Config config_;
    dwe::core::HmacSha256 hmac_;
    std::unordered_map<std::uint64_t, std::uint64_t> used_;  // token_id -> expires_at
    Stats stats_;
};

} // namespace dwe::network
