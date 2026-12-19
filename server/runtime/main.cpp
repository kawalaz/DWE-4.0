#include "dwe/core/Cli.h"
#include "dwe/core/Crypto.h"
#include "dwe/core/SecretFile.h"
#include "dwe/network/LossyTransport.h"
#include "dwe/network/Server.h"
#include "dwe/network/TransportFactory.h"

#include <atomic>
#include <csignal>
#include <iostream>
#include <memory>
#include <vector>
#include <string>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace {
std::atomic<bool> g_stop{false};
extern "C" void on_signal(int) { g_stop = true; }

void usage() {
    std::cerr <<
        "Usage: dwe_server [port] [max-sessions] [options]\n"
        "  --transport udp|gns     datagram transport (default udp; gns needs a DWE_WITH_GNS build)\n"
        "  --verbose               log every packet-level event\n"
        "  --no-echo               do not echo application messages back\n"
        "  --rate-pps N            per-SESSION packet limit, packets/s, applied after authentication (default 200; burst = 2x)\n"
        "  --rate-kbps N           per-SESSION byte limit, KiB/s (default 256; burst = 2x)\n"
        "  --no-rate-limit         disable all rate limiting (not for production)\n"
        "  --drop P                drop a fraction P (0-1) of datagrams in both directions (loss testing)\n"
        "  --auth-secret-file PATH require login tokens signed with the hex secret in PATH (>= 16 bytes; on POSIX the\n"
        "                          file must not be readable by group/others). Mint tokens with dwe_token.\n"
        "                          Same via the environment variable DWE_AUTH_SECRET. Without a secret every\n"
        "                          client is an anonymous guest.\n"
        "  --auth-secret HEX       the same, but the secret is visible in the process list: prefer the file\n"
        "  --auth-secret-previous-file PATH | --auth-secret-previous HEX\n"
        "                          secret that is still ACCEPTED but no longer used for signing (rotation); repeatable\n"
        "  --token-reuse           allow a token to be used more than once (default: single use)\n"
        "  --duplicate-login kick|reject   a player logging in twice: replace the old session (default) or refuse the new one\n"
        "  --stats-interval SEC    print a statistics line every SEC seconds (default: only at shutdown)\n";
}

void print_stats(const dwe::network::Server& server) {
    const auto& s = server.stats();
    const auto& m = server.connections().stats();
    const auto c = server.connections().aggregate_channel_stats();
    std::cout << "stats: sessions=" << server.connections().active_sessions()
              << " created=" << m.sessions_created << " expired=" << m.sessions_expired << " failed=" << m.sessions_failed
              << " | rx=" << s.datagrams_received << " tx=" << s.packets_sent
              << " malformed=" << s.malformed << " rate_limited=" << s.rate_limited
              << " (hello " << m.rate_limited_hellos << ") | delivered=" << s.messages_delivered
              << " retransmits=" << c.reliable.retransmissions << " (fast " << c.reliable.fast_retransmissions << ")"
              << " dup_dropped=" << (c.reliable.duplicates + c.duplicates_dropped)
              << " stale_dropped=" << c.stale_dropped
              << " | challenges=" << m.challenges_sent << " bad_cookies=" << m.cookie_failures
              << " auth_ok=" << m.auth_accepted << " auth_rejected=" << m.auth_rejected
              << " tag_failures=" << m.tag_failures << " replays=" << m.replays_dropped
              << " | dropped: malformed=" << m.dropped_malformed << " unsolicited=" << m.dropped_unsolicited
              << " hello_limited=" << m.hello_endpoint_limited << " verification_shed=" << m.verification_shed
              << " session_limited=" << m.session_rate_limited << " | rng_failures=" << m.rng_failures
              << " cookie_secret_rotations=" << m.cookie_secret_rotations << std::endl;
}
} // namespace

int main(int argc, char** argv) {
    using namespace dwe::core;
    dwe::network::ServerConfig config;
    std::string transport_name = "udp";
    bool verbose = false, rate_limit = true;
    double drop = 0.0;
    std::vector<std::uint8_t> auth_secret;
    std::string auth_secret_file;
    std::vector<std::vector<std::uint8_t>> previous_secrets;
    bool token_reuse = false;
    dwe::network::DuplicateLoginPolicy duplicate_policy = dwe::network::DuplicateLoginPolicy::KickExisting;
    std::uint64_t stats_interval = 0, pps = 200, kbps = 256;

    int positional = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto value = [&](const char* name) -> const char* {
            if (i + 1 >= argc) { std::cerr << "DWE server: " << name << " needs a value\n"; usage(); std::exit(2); }
            return argv[++i];
        };
        if (arg == "--transport") transport_name = value("--transport");
        else if (arg == "--verbose") verbose = true;
        else if (arg == "--no-echo") config.echo = false;
        else if (arg == "--no-rate-limit") rate_limit = false;
        else if (arg == "--rate-pps") {
            const auto v = parse_unsigned(value("--rate-pps"), 1, 10000000);
            if (!v) { std::cerr << "DWE server: invalid --rate-pps\n"; return 2; }
            pps = *v;
        } else if (arg == "--rate-kbps") {
            const auto v = parse_unsigned(value("--rate-kbps"), 2, 100000000);  // burst must fit one 1200-byte datagram
            if (!v) { std::cerr << "DWE server: invalid --rate-kbps (minimum 2)\n"; return 2; }
            kbps = *v;
        } else if (arg == "--drop") {
            const auto v = parse_fraction(value("--drop"), 0.0, 1.0);
            if (!v) { std::cerr << "DWE server: invalid --drop (expected 0-1)\n"; return 2; }
            drop = *v;
        } else if (arg == "--auth-secret") {
            const auto v = parse_hex(value("--auth-secret"), 16, 1024);
            if (!v) { std::cerr << "DWE server: --auth-secret must be hexadecimal, at least 16 bytes (32 hex digits)\n"; return 2; }
            auth_secret = *v;
        } else if (arg == "--auth-secret-file") {
            auth_secret_file = value("--auth-secret-file");
        } else if (arg == "--auth-secret-previous") {
            const auto v = parse_hex(value("--auth-secret-previous"), 16, 1024);
            if (!v) { std::cerr << "DWE server: --auth-secret-previous must be hexadecimal, at least 16 bytes\n"; return 2; }
            previous_secrets.push_back(*v);
        } else if (arg == "--auth-secret-previous-file") {
            std::string err;
            const auto v = load_secret_file(value("--auth-secret-previous-file"), 16, &err);
            if (!v) { std::cerr << "DWE server: " << err << '\n'; return 2; }
            previous_secrets.push_back(*v);
        } else if (arg == "--token-reuse") {
            token_reuse = true;
        } else if (arg == "--duplicate-login") {
            const std::string mode = value("--duplicate-login");
            if (mode == "kick") duplicate_policy = dwe::network::DuplicateLoginPolicy::KickExisting;
            else if (mode == "reject") duplicate_policy = dwe::network::DuplicateLoginPolicy::RejectNew;
            else { std::cerr << "DWE server: --duplicate-login expects kick or reject\n"; return 2; }
        } else if (arg == "--stats-interval") {
            const auto v = parse_unsigned(value("--stats-interval"), 1, 86400);
            if (!v) { std::cerr << "DWE server: invalid --stats-interval\n"; return 2; }
            stats_interval = *v;
        } else if (arg == "--help" || arg == "-h") { usage(); return 0; }
        else if (!arg.empty() && arg[0] == '-') { std::cerr << "DWE server: unknown option " << arg << '\n'; usage(); return 2; }
        else if (positional == 0) {
            const auto port = parse_port(arg.c_str());
            if (!port) { std::cerr << "DWE server: invalid port \"" << arg << "\" (expected 1-65535)\n"; usage(); return 2; }
            config.port = *port;
            ++positional;
        } else if (positional == 1) {
            const auto v = parse_unsigned(arg.c_str(), 1, 1000000);
            if (!v) { std::cerr << "DWE server: invalid max-sessions (expected 1-1000000)\n"; return 2; }
            config.connection.max_sessions = static_cast<std::size_t>(*v);
            ++positional;
        } else { std::cerr << "DWE server: unexpected argument " << arg << '\n'; usage(); return 2; }
    }
    if (rate_limit) {
        config.connection.rate.session_packets = {static_cast<double>(pps), 2.0 * static_cast<double>(pps), true};
        config.connection.rate.session_bytes = {static_cast<double>(kbps) * 1024.0, 2.0 * static_cast<double>(kbps) * 1024.0, true};
    } else {
        config.connection.rate = dwe::network::RateLimitConfig::unlimited();
    }

    config.connection.security.duplicate_login = duplicate_policy;

    // Where does the login secret come from? An explicit --auth-secret, a file, or the environment.
    std::string secret_error;
    if (auth_secret.empty() && !auth_secret_file.empty()) {
        const auto loaded = load_secret_file(auth_secret_file, 16, &secret_error);
        if (!loaded) { std::cerr << "DWE server: " << secret_error << '\n'; return 2; }
        auth_secret = *loaded;
    }
    if (auth_secret.empty()) {
        const auto from_env = secret_from_environment("DWE_AUTH_SECRET", 16, &secret_error);
        if (!secret_error.empty()) { std::cerr << "DWE server: " << secret_error << '\n'; return 2; }
        if (from_env) auth_secret = *from_env;
    }
    if (!auth_secret.empty() && auth_secret.size() < 32) {
        std::cerr << "DWE server: warning: the login secret is shorter than 32 bytes; use 32 random bytes (64 hex digits)\n";
    }
    if (auth_secret.empty() && !previous_secrets.empty()) { std::cerr << "DWE server: --auth-secret-previous needs a current secret\n"; return 2; }
    if (!auth_secret.empty()) {
        try {
            dwe::network::TokenAuthenticator::Config token_config;
            token_config.secret = auth_secret;
            token_config.accept_also = previous_secrets;
            token_config.single_use = !token_reuse;
            config.connection.security.authenticator = std::make_shared<dwe::network::TokenAuthenticator>(token_config);
        } catch (const std::exception& e) {
            std::cerr << "DWE server: " << e.what() << '\n';
            return 2;
        }
        secure_zero(auth_secret.data(), auth_secret.size());
        for (auto& old : previous_secrets) secure_zero(old.data(), old.size());
    }

    std::string error;
    std::unique_ptr<dwe::network::ITransport> transport = dwe::network::create_transport(transport_name, &error);
    if (!transport) { std::cerr << "DWE server: " << error << '\n'; return 2; }
    if (drop > 0.0) transport = std::make_unique<dwe::network::LossyTransport>(std::move(transport), drop, 1);

    std::unique_ptr<dwe::network::Server> server_ptr;
    try {
        server_ptr = std::make_unique<dwe::network::Server>(std::move(transport), config);
    } catch (const std::exception& e) {   // e.g. the system has no secure random source: refuse to run
        std::cerr << "DWE server: " << e.what() << '\n';
        return 1;
    }
    dwe::network::Server& server = *server_ptr;
    server.set_verbose(verbose);
    server.set_log([](const std::string& line) { std::cout << line << std::endl; });
    if (!server.start(&error)) { std::cerr << "DWE server: " << error << '\n'; return 1; }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::cout << "DWE Foundation 0.4.1 server listening on " << transport_name << " port " << server.port()
              << " | max sessions: " << config.connection.max_sessions
              << " | rate limit: " << (rate_limit ? std::to_string(pps) + " pkt/s, " + std::to_string(kbps) + " KiB/s per endpoint" : std::string("off"))
              << " | login: " << (auth_secret.empty() ? std::string("anonymous guests") : std::string(token_reuse ? "signed tokens (reusable)" : "signed tokens (single use)"))
              << (drop > 0.0 ? " | simulated loss: " + std::to_string(drop) : std::string())
              << "\nPress Ctrl+C to stop." << std::endl;

    auto last_stats = std::chrono::steady_clock::now();
    while (!g_stop) {
        server.poll();
        if (stats_interval != 0 && std::chrono::steady_clock::now() - last_stats >= std::chrono::seconds(stats_interval)) {
            last_stats = std::chrono::steady_clock::now();
            print_stats(server);
        }
    }
    std::cout << "Shutting down: notifying " << server.connections().active_sessions() << " session(s)..." << std::endl;
    server.shutdown();
    print_stats(server);
    return 0;
}
