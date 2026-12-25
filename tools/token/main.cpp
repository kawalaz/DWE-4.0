// dwe_token - mints a login token for dwe_server (what a login service would do).
//
//   dwe_token <secret-hex> <player-id> [ttl-seconds]
//   dwe_token --secret-file PATH <player-id> [ttl-seconds]     (or set DWE_AUTH_SECRET)
//
// The secret must be at least 16 bytes. Prefer --secret-file / DWE_AUTH_SECRET: a secret on the command line
// is visible in the process list. The token is signed with the shared secret, expires after ttl-seconds
// (default 300) and is accepted once.
#include "dwe/core/Cli.h"
#include "dwe/core/Crypto.h"
#include "dwe/core/SecretFile.h"
#include "dwe/network/Authenticator.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    using namespace dwe::core;
    std::vector<std::string> args(argv + 1, argv + argc);
    std::optional<std::vector<std::uint8_t>> secret;
    std::string error;
    const std::size_t min_bytes = dwe::network::TokenAuthenticator::kMinSecretBytes;
    if (!args.empty() && args[0] == "--secret-file") {
        if (args.size() < 3) { std::cerr << "dwe_token: --secret-file needs a path and a player id\n"; return 2; }
        secret = load_secret_file(args[1], min_bytes, &error);
        args.erase(args.begin(), args.begin() + 2);
    } else if (args.size() >= 2 && std::getenv("DWE_AUTH_SECRET") == nullptr) {
        secret = parse_hex(args[0].c_str(), min_bytes, 1024);
        if (!secret) error = "the secret must be hexadecimal, at least 16 bytes (32 hex digits)";
        args.erase(args.begin());
    } else {
        secret = secret_from_environment("DWE_AUTH_SECRET", min_bytes, &error);
        if (!secret && error.empty()) error = "no secret: give <secret-hex>, --secret-file PATH or set DWE_AUTH_SECRET";
    }
    if (!secret) { std::cerr << "dwe_token: " << error << "\n"; return 2; }
    if (args.empty() || args.size() > 2) {
        std::cerr << "Usage: dwe_token (<secret-hex> | --secret-file PATH) <player-id> [ttl-seconds]\n";
        return 2;
    }
    const auto player = parse_unsigned(args[0].c_str(), 1, ~0ULL >> 1);
    const auto ttl = args.size() == 2 ? parse_unsigned(args[1].c_str(), 1, 86400 * 365) : std::optional<std::uint64_t>(300);
    if (!player) { std::cerr << "dwe_token: invalid player id (expected a number >= 1)\n"; return 2; }
    if (!ttl) { std::cerr << "dwe_token: invalid ttl\n"; return 2; }
    std::uint8_t id_bytes[8];
    if (!os_random(id_bytes, sizeof(id_bytes))) { std::cerr << "dwe_token: no secure random source available\n"; return 1; }
    std::uint64_t token_id = 0;
    for (const auto b : id_bytes) token_id = (token_id << 8) | b;
    const auto now = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::cout << to_hex(dwe::network::TokenAuthenticator::issue(*secret, *player, now + *ttl, token_id)) << "\n";
    secure_zero(secret->data(), secret->size());
    return 0;
}
