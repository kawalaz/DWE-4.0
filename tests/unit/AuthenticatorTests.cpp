// TokenAuthenticator in isolation: every byte of a token is protected, expiry is exact, single use is
// enforced, the bookkeeping is bounded and fails closed. Plus the anonymous authenticator.
#include "dwe/network/Authenticator.h"

#include <cstdlib>
#include <iostream>
#include <string>

using namespace dwe::network;

namespace {
int failures = 0;
void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}
const TimePoint t0{};
const NetworkEndpoint ep{"10.0.0.1", 1};

AuthResult attempt(TokenAuthenticator& a, const std::vector<std::uint8_t>& credentials) {
    return a.begin(1, AuthRequest{ep, 1, std::span<const std::uint8_t>(credentials)}, t0);
}
}

int main() {
    const std::vector<std::uint8_t> secret(32, 0x5C);
    std::uint64_t now = 10'000;
    auto make = [&](bool single_use = true, std::size_t max = 100000) {
        TokenAuthenticator::Config c;
        c.secret = secret;
        c.single_use = single_use;
        c.max_remembered_tokens = max;
        c.unix_time = [&] { return now; };
        return TokenAuthenticator(c);
    };

    // A valid token.
    {
        auto auth = make();
        const auto token = TokenAuthenticator::issue(secret, 4242, now + 60, 99);
        check(token.size() == TokenAuthenticator::kTokenSize, "tokens are 41 bytes");
        const auto r = attempt(auth, token);
        check(r.status == AuthStatus::Accepted && r.identity.player_id == 4242, "a valid token is accepted with its player ID");
        check(TokenAuthenticator::issue(secret, 4242, now + 60, 99) == token, "issuing is deterministic");
    }
    // Every single byte of the token is authenticated: flipping any bit of body or tag is rejected.
    {
        const auto token = TokenAuthenticator::issue(secret, 4242, now + 60, 99);
        int accepted = 0, total = 0;
        for (std::size_t byte = 0; byte < token.size(); ++byte) {
            for (int bit = 0; bit < 8; ++bit) {
                auto auth = make(false);
                auto t = token;
                t[byte] = static_cast<std::uint8_t>(t[byte] ^ (1u << bit));
                ++total;
                accepted += attempt(auth, t).status == AuthStatus::Accepted ? 1 : 0;
            }
        }
        check(accepted == 0, "flipping any single bit of any of the 41 bytes (including each tag byte) is rejected (" + std::to_string(total) + " variants)");
    }
    // Lengths.
    {
        auto auth = make();
        const auto token = TokenAuthenticator::issue(secret, 1, now + 60, 1);
        int accepted = 0;
        for (std::size_t len = 0; len <= 60; ++len) {
            if (len == TokenAuthenticator::kTokenSize) continue;
            std::vector<std::uint8_t> t(len, 0);
            for (std::size_t i = 0; i < len && i < token.size(); ++i) t[i] = token[i];
            accepted += attempt(auth, t).status == AuthStatus::Accepted ? 1 : 0;
        }
        check(accepted == 0, "truncated or extended tokens are rejected");
        check(attempt(auth, {}).status == AuthStatus::Rejected, "empty credentials are rejected");
    }
    // A token signed with another secret.
    {
        auto auth = make();
        const std::vector<std::uint8_t> other(32, 0x5D);
        check(attempt(auth, TokenAuthenticator::issue(other, 1, now + 60, 1)).status == AuthStatus::Rejected, "a token signed with another secret is rejected");
    }
    // Expiry is exact: valid while expires_at > now, invalid at expires_at.
    {
        auto auth = make(false);
        const auto token = TokenAuthenticator::issue(secret, 1, now + 10, 1);
        check(attempt(auth, token).status == AuthStatus::Accepted, "valid before expiry");
        now += 9;
        check(attempt(auth, token).status == AuthStatus::Accepted, "still valid one second before expiry");
        now += 1;
        check(attempt(auth, token).status == AuthStatus::Rejected, "invalid at the exact expiry second");
        now -= 10;
    }
    // Player 0 is reserved for anonymous guests: a signed token for it is refused.
    {
        auto auth = make();
        check(attempt(auth, TokenAuthenticator::issue(secret, 0, now + 60, 1)).status == AuthStatus::Rejected, "a token for player 0 is refused");
    }
    // Single use.
    {
        auto auth = make(true);
        const auto token = TokenAuthenticator::issue(secret, 5, now + 60, 7);
        check(attempt(auth, token).status == AuthStatus::Accepted && attempt(auth, token).status == AuthStatus::Rejected, "a single-use token works once");
        check(attempt(auth, TokenAuthenticator::issue(secret, 5, now + 60, 8)).status == AuthStatus::Accepted, "another token ID works");
        auto multi = make(false);
        check(attempt(multi, token).status == AuthStatus::Accepted && attempt(multi, token).status == AuthStatus::Accepted, "single_use=false allows reuse");
    }
    // The used-token table is bounded and FAILS CLOSED; expired entries are purged to make room.
    {
        auto auth = make(true, 2);
        check(attempt(auth, TokenAuthenticator::issue(secret, 1, now + 100, 1)).status == AuthStatus::Accepted, "token 1");
        check(attempt(auth, TokenAuthenticator::issue(secret, 2, now + 100, 2)).status == AuthStatus::Accepted, "token 2");
        check(attempt(auth, TokenAuthenticator::issue(secret, 3, now + 100, 3)).status == AuthStatus::Rejected && auth.stats().rejected_table_full == 1,
              "when the table is full of live tokens a new token is refused (fail closed), not waved through");
        now += 101;  // the remembered tokens expire
        check(attempt(auth, TokenAuthenticator::issue(secret, 3, now + 100, 3)).status == AuthStatus::Accepted, "expired entries are purged, so new tokens work again");
        now -= 101;
    }
    // Anonymous authenticator.
    {
        AnonymousAuthenticator anon;
        const std::vector<std::uint8_t> junk = {1, 2, 3};
        const auto r = anon.begin(1, AuthRequest{ep, 1, junk}, t0);
        check(r.status == AuthStatus::Accepted && r.identity.player_id == 0, "the anonymous authenticator admits everybody as player 0");
    }

    if (failures == 0) std::cout << "All DWE authenticator tests passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
