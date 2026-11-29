// dwe_token - mints a login token for dwe_server --auth-secret (what a login service would do).
//
//   dwe_token <secret-hex> <player-id> [ttl-seconds]     prints the token as hex
//
// The token is signed with the shared secret, expires after ttl-seconds (default 300) and is accepted once.
#include "dwe/core/Cli.h"
#include "dwe/core/Crypto.h"
#include "dwe/network/Authenticator.h"

#include <chrono>
#include <cstdint>
#include <iostream>

int main(int argc, char** argv) {
    using namespace dwe::core;
    if (argc < 3 || argc > 4) {
        std::cerr << "Usage: dwe_token <secret-hex (>= 16 bytes)> <player-id> [ttl-seconds]\n";
        return 2;
    }
    const auto secret = parse_hex(argv[1], 16, 1024);
    const auto player = parse_unsigned(argv[2], 1, ~0ULL >> 1);
    const auto ttl = argc == 4 ? parse_unsigned(argv[3], 1, 86400 * 365) : std::optional<std::uint64_t>(300);
    if (!secret) { std::cerr << "dwe_token: the secret must be hexadecimal, at least 16 bytes (32 hex digits)\n"; return 2; }
    if (!player) { std::cerr << "dwe_token: invalid player id (expected a number >= 1)\n"; return 2; }
    if (!ttl) { std::cerr << "dwe_token: invalid ttl\n"; return 2; }
    std::uint8_t id_bytes[8];
    os_random(id_bytes, sizeof(id_bytes));
    std::uint64_t token_id = 0;
    for (const auto b : id_bytes) token_id = (token_id << 8) | b;
    const auto now = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::cout << to_hex(dwe::network::TokenAuthenticator::issue(*secret, *player, now + *ttl, token_id)) << "\n";
    return 0;
}
