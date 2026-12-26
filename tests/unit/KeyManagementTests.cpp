// Key management: cookie-secret rotation, behaviour when the system random source fails (no weak keys, nobody
// kicked), zeroization, login-secret rotation and weak-secret refusal, loading secrets from files and the
// environment, the OS random source.
#include "dwe/core/Crypto.h"
#include "dwe/core/SecretFile.h"
#include "dwe/network/ClientConnection.h"
#include "dwe/network/ConnectionManager.h"
#include "dwe/network/SimulatedNetwork.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

using namespace std::chrono;
using namespace dwe::core;
using namespace dwe::network;
namespace fs = std::filesystem;

namespace {
int failures = 0;
void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}
const auto t0 = TimePoint{} + seconds(100);

// A random source that can be switched off to simulate an operating-system failure.
struct SwitchableRandom {
    std::shared_ptr<bool> fail = std::make_shared<bool>(false);
    RandomFn inner;
    explicit SwitchableRandom(std::uint64_t seed) : inner(deterministic_random(seed)) {}
    RandomFn fn() const {
        auto f = fail;
        auto in = inner;
        return [f, in](std::uint8_t* out, std::size_t n) { return *f ? false : in(out, n); };
    }
};

Packet hello(std::uint64_t nonce, const std::vector<std::uint8_t>& cookie, const std::vector<std::uint8_t>& credentials = {}) {
    HelloMessage h;
    h.nonce = nonce;
    h.cookie = cookie;
    if (!cookie.empty()) h.credentials = credentials;
    Packet p;
    p.type = MessageType::Hello;
    p.sequence = 1;
    encode_hello_payload(h, p.payload);
    return p;
}
std::vector<std::uint8_t> get_cookie(ConnectionManager& m, const NetworkEndpoint& ep, std::uint64_t nonce, TimePoint now) {
    const auto r = m.process(hello(nonce, {}), ep, now);
    ChallengeMessage c;
    if (!r.response || !decode_challenge_payload(r.response->payload, c)) return {};
    return std::vector<std::uint8_t>(c.cookie.begin(), c.cookie.end());
}
}

int main() {
    // ------------------------------------------------------------------ cookie-secret rotation
    {
        ConnectionConfig cfg;
        cfg.security.random = deterministic_random(1);
        cfg.security.cookie_interval = hours(1);               // so only the KEY, not the epoch, decides validity
        cfg.security.cookie_secret_lifetime = seconds(60);
        cfg.rate = RateLimitConfig::unlimited();
        ConnectionManager m(cfg);
        m.update(t0);  // starts the rotation clock
        const NetworkEndpoint a{"10.1.1.1", 1000}, b{"10.1.1.2", 1000};
        const auto cookie_a = get_cookie(m, a, 11, t0 + seconds(10));  // signed with the first secret
        check(cookie_a.size() == kCookieSize, "a cookie was issued");
        check(m.process(hello(11, cookie_a), a, t0 + seconds(11)).session_created, "valid before any rotation");

        m.update(t0 + seconds(60));
        check(m.stats().cookie_secret_rotations == 1, "the secret was rotated after its lifetime");
        const auto cookie_a2 = get_cookie(m, NetworkEndpoint{"10.1.1.3", 1000}, 12, t0 + seconds(5));  // (issued under key 1; stale clock is fine here)
        (void)cookie_a2;
        // A cookie issued under the OLD secret just before the rotation is still accepted for a while...
        const auto before = get_cookie(m, b, 13, t0 + seconds(61));   // issued under the NEW secret
        check(m.process(hello(13, before), b, t0 + seconds(62)).session_created, "a cookie issued under the new secret works");
        ConnectionManager m2(cfg);
        m2.update(t0);
        const NetworkEndpoint c{"10.2.2.2", 2000};
        const auto old_cookie = get_cookie(m2, c, 21, t0 + seconds(59));  // under key 0, just before the rotation
        m2.update(t0 + seconds(60));
        check(m2.process(hello(21, old_cookie), c, t0 + seconds(61)).session_created, "a cookie issued just before a rotation survives it (previous secret still accepted)");

        // ...but not for ever: after the second rotation the first secret is gone.
        ConnectionManager m3(cfg);
        m3.update(t0);
        const NetworkEndpoint d{"10.3.3.3", 3000};
        const auto key0_cookie = get_cookie(m3, d, 31, t0 + seconds(10));
        m3.update(t0 + seconds(60));    // rotation 1: key0 becomes 'previous'
        m3.update(t0 + seconds(121));   // rotation 2: key0 is dropped
        check(m3.stats().cookie_secret_rotations == 2, "two rotations");
        check(m3.process(hello(31, key0_cookie), d, t0 + seconds(122)).challenged, "a cookie signed with a secret that is two rotations old is refused (even though its epoch is still current)");
        const auto key2_cookie = get_cookie(m3, d, 32, t0 + seconds(122));
        check(m3.process(hello(32, key2_cookie), d, t0 + seconds(123)).session_created, "a fresh cookie works");
    }

    // ------------------------------------------------------------------ failure of the system random source
    {
        SwitchableRandom rnd(7);
        ConnectionConfig cfg;
        cfg.security.random = rnd.fn();
        cfg.rate = RateLimitConfig::unlimited();
        *rnd.fail = true;
        bool threw = false;
        try { ConnectionManager m(cfg); } catch (const std::runtime_error&) { threw = true; }
        check(threw, "without secure randomness the server refuses to start (no weak cookie secret)");
        *rnd.fail = false;

        // A failure while creating a session key: the login is refused, no session, no weak key.
        ConnectionManager m(cfg);
        const NetworkEndpoint e{"10.4.4.4", 4000};
        const auto cookie = get_cookie(m, e, 41, t0);
        *rnd.fail = true;
        const auto refused = m.process(hello(41, cookie), e, t0);
        RejectMessage rj;
        check(refused.response && refused.response->type == MessageType::Reject && decode_reject_payload(refused.response->payload, rj) &&
                  rj.reason == RejectReason::AuthenticationUnavailable, "a failed random source gives Reject(AuthenticationUnavailable)");
        check(m.active_sessions() == 0 && m.stats().rng_failures == 1, "no session was created and the failure was counted");
        *rnd.fail = false;
        check(m.process(hello(41, cookie), e, t0 + seconds(1)).session_created, "when the source recovers the same client logs in");

        // A failed login must not disturb anybody else: nobody is kicked.
        TokenAuthenticator::Config tc;
        tc.secret = std::vector<std::uint8_t>(32, 0x42);
        tc.single_use = false;
        tc.unix_time = [] { return std::uint64_t{1000}; };
        ConnectionConfig acfg = cfg;
        acfg.security.authenticator = std::make_shared<TokenAuthenticator>(tc);
        acfg.rate.auth_attempts_per_endpoint = TokenBucketConfig::unlimited();
        ConnectionManager am(acfg);
        const auto token = TokenAuthenticator::issue(tc.secret, 77, 5000, 1);
        const NetworkEndpoint first{"10.5.5.1", 5000}, second{"10.5.5.2", 5000};
        const auto ck1 = get_cookie(am, first, 51, t0);
        const auto r1 = am.process(hello(51, ck1, token), first, t0);
        check(r1.session_created, "player 77 logs in");
        const auto ck2 = get_cookie(am, second, 52, t0);
        *rnd.fail = true;
        const auto r2 = am.process(hello(52, ck2, token), second, t0);
        check(!r2.session_created && am.has_session(r1.session_id) && am.session_of_player(77) == r1.session_id && am.stats().duplicate_logins_replaced == 0,
              "a duplicate login that fails on randomness does NOT kick the existing session");
        *rnd.fail = false;

        // A failure while rotating the cookie secret: keep the old key, retry shortly, never weaken.
        SwitchableRandom rnd2(9);
        ConnectionConfig rcfg;
        rcfg.security.random = rnd2.fn();
        rcfg.security.cookie_secret_lifetime = seconds(60);
        rcfg.rate = RateLimitConfig::unlimited();
        ConnectionManager rm(rcfg);
        rm.update(t0);
        *rnd2.fail = true;
        rm.update(t0 + seconds(60));
        check(rm.stats().cookie_secret_rotations == 0 && rm.stats().rng_failures == 1, "a failed rotation keeps the current secret and is counted");
        const NetworkEndpoint g{"10.6.6.6", 6000};
        const auto during_failure = get_cookie(rm, g, 61, t0 + seconds(61));
        check(during_failure.size() == kCookieSize, "cookies keep being issued (with the current secret) while the random source is down");
        check(rm.process(hello(61, during_failure), g, t0 + seconds(61)).response->type == MessageType::Reject && rm.active_sessions() == 0,
              "...but no login completes without randomness (no session key can be made)");
        *rnd2.fail = false;
        rm.update(t0 + seconds(70));
        check(rm.stats().cookie_secret_rotations == 1, "the rotation is retried shortly and succeeds when the source recovers");
        check(rm.process(hello(61, during_failure), g, t0 + seconds(71)).session_created, "a cookie issued under the old secret during the outage is still valid afterwards");

        // The client never falls back to a guessable nonce.
        SimulatedNetwork net;
        auto transport = net.create_transport("10.7.7.7");
        transport->open(0);
        ClientConfig cc;
        cc.host = "10.0.0.1";
        cc.port = 27015;
        cc.random = [](std::uint8_t*, std::size_t) { return false; };
        ClientConnection client(*transport, cc, [&net] { return net.now(); });
        client.connect();
        check(client.state() == ClientState::Failed && client.failure_reason() == "no secure random source available",
              "a client without secure randomness refuses to connect");
    }

    // ------------------------------------------------------------------ zeroization
    {
        alignas(HmacSha256) unsigned char storage[sizeof(HmacSha256)];
        const std::vector<std::uint8_t> key(32, 0xAB);
        auto* h = new (storage) HmacSha256(key);
        std::size_t nonzero = 0;
        for (auto b : storage) nonzero += b != 0;
        check(nonzero > 40, "the key schedule occupies memory before destruction (" + std::to_string(nonzero) + " non-zero bytes)");
        h->~HmacSha256();
        volatile unsigned char* v = storage;
        std::size_t left = 0;
        for (std::size_t i = 0; i < sizeof(storage); ++i) left += v[i] != 0;
        check(left == 0, "destroying an HmacSha256 wipes its key schedule from memory (" + std::to_string(left) + " non-zero bytes left)");

        Sha256 s;
        const std::uint8_t data[3] = {1, 2, 3};
        s.update(data, 3);
        s.wipe();
        check(Sha256::hash(std::span<const std::uint8_t>(data, 3)) == [&] { Sha256 t; t.update(data, 3); return t.finish(); }(), "hashing still works");
    }

    // ------------------------------------------------------------------ login-secret rotation and weak secrets
    {
        const std::vector<std::uint8_t> old_secret(32, 0x01), new_secret(32, 0x02), stranger(32, 0x03);
        std::uint64_t now = 1000;
        auto make = [&](std::vector<std::vector<std::uint8_t>> accept_also, std::vector<std::uint8_t> primary) {
            TokenAuthenticator::Config c;
            c.secret = std::move(primary);
            c.accept_also = std::move(accept_also);
            c.single_use = false;
            c.unix_time = [&] { return now; };
            return std::make_unique<TokenAuthenticator>(c);
        };
        auto login = [&](TokenAuthenticator& a, const std::vector<std::uint8_t>& token) {
            return a.begin(1, AuthRequest{NetworkEndpoint{"10.0.0.1", 1}, 1, token}, t0).status == AuthStatus::Accepted;
        };
        const auto token_old = TokenAuthenticator::issue(old_secret, 5, now + 600, 1);
        const auto token_new = TokenAuthenticator::issue(new_secret, 5, now + 600, 2);
        const auto token_stranger = TokenAuthenticator::issue(stranger, 5, now + 600, 3);
        auto before = make({}, old_secret);
        check(login(*before, token_old) && !login(*before, token_new), "before rotation only the old secret's tokens work");
        auto during = make({old_secret}, new_secret);
        check(login(*during, token_old) && login(*during, token_new) && !login(*during, token_stranger), "during rotation tokens of both secrets work, a stranger's do not");
        auto after = make({}, new_secret);
        check(!login(*after, token_old) && login(*after, token_new), "after the old secret is retired its tokens stop working");

        auto throws = [&](auto make_fn) { try { make_fn(); } catch (const std::invalid_argument&) { return true; } return false; };
        check(throws([&] { make({}, std::vector<std::uint8_t>(15, 1)); }), "a 15-byte login secret is refused");
        check(throws([&] { make({}, {}); }), "an empty login secret is refused");
        check(throws([&] { make({std::vector<std::uint8_t>(8, 1)}, new_secret); }), "a weak retired secret is refused too");
        check(throws([&] { make({old_secret, stranger, old_secret, stranger}, new_secret); }), "more than 4 secrets are refused");
        check(!throws([&] { make({old_secret, stranger, stranger}, new_secret); }), "4 secrets are fine");
        check(!throws([&] { make({}, std::vector<std::uint8_t>(16, 1)); }), "exactly 16 bytes is accepted");
    }

    // ------------------------------------------------------------------ secrets from files and the environment
    {
        const fs::path dir = fs::temp_directory_path() / ("dwe_keys_" + std::to_string(steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir);
        auto write = [&](const std::string& name, const std::string& content, bool restrict_access = true) {
            const fs::path p = dir / name;
            std::ofstream(p, std::ios::binary) << content;
            if (restrict_access) fs::permissions(p, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);
            return p.string();
        };
        const std::string good_hex = "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
        std::string err;
        const auto impossible_minimum = std::numeric_limits<std::size_t>::max();
        auto ok = load_secret_file(write("good", good_hex + "\n"), 16, &err);
        const std::string maximum_secret_hex(4096 * 2, 'a');
        const std::string oversized_secret_hex(4097 * 2, 'a');
        check(load_secret_file(write("maximum_secret", maximum_secret_hex), 4096, &err).has_value(),
              "a file secret at the 4096-byte maximum is accepted");
        check(!load_secret_file(write("oversized_secret", oversized_secret_hex), 16, &err),
              "a file secret above the 4096-byte maximum is refused");
        check(!load_secret_file(write("too_large_minimum", good_hex), impossible_minimum, &err) &&
                  err.find("4096-byte maximum") != std::string::npos,
              "an impossible file-secret minimum is rejected without diagnostic overflow");
        const std::string good_path = write("nul_path", good_hex);
        const std::string nul_path = good_path + static_cast<char>(0) + "ignored";
        check(!load_secret_file(nul_path, 16, &err) && err.find("null byte") != std::string::npos,
              "a secret-file path with an embedded null byte is refused");
        const std::string nul_content = good_hex + std::string(1, '\0') + "ignored";
        check(!load_secret_file(write("nul_content", nul_content), 16, &err) &&
                  err.find("null byte") != std::string::npos,
              "a secret file with an embedded null byte is refused rather than truncated");
        check(ok && ok->size() == 32 && (*ok)[0] == 0x00 && (*ok)[31] == 0xff, "a hex secret with a trailing newline loads");
        check(load_secret_file(write("crlf", "  " + good_hex + "\r\n"), 16, &err).has_value(), "surrounding whitespace and CRLF are ignored");
        check(!load_secret_file(write("short", "0011223344"), 16, &err) && !err.empty(), "a secret shorter than the minimum is refused");
        check(load_secret_file(write("good_after_error", good_hex), 16, &err).has_value() && err.empty(),
              "a successful secret-file load clears a previous error");
        check(!load_secret_file(write("nothex", "zz11223344556677889900112233445566"), 16, &err), "a non-hex secret is refused");
        check(!load_secret_file(write("empty", ""), 16, &err), "an empty file is refused");
        check(!load_secret_file((dir / "missing").string(), 16, &err) && err.find("cannot read") != std::string::npos, "a missing file is reported");
        check(!load_secret_file(dir.string(), 16, &err), "a directory is refused");
        const std::string regular_file_parent = write("secret_parent_file", good_hex);
        check(!load_secret_file((fs::path(regular_file_parent) / "child").string(), 16, &err),
              "a secret file path beneath a regular-file parent component is refused");
        const std::string oversized_line(16 * 1024 + 1, 'a');
        check(!load_secret_file(write("oversized", oversized_line + "\n" + good_hex), 16, &err) &&
                  err.find("cannot read") != std::string::npos,
              "a secret file with an oversized first line is refused");
#ifndef _WIN32
        const std::string open_file = write("open", good_hex, /*restrict_access=*/false);
        fs::permissions(open_file, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read | fs::perms::others_read, fs::perm_options::replace);
        check(!load_secret_file(open_file, 16, &err) && err.find("0600 or 0400") != std::string::npos, "a secret file readable by group/others is refused");
        const std::string owner_read_write = write("owner_read_write", good_hex);
        fs::permissions(owner_read_write, fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace);
        check(load_secret_file(owner_read_write, 16, &err).has_value(),
              "mode 0600 is accepted");
        const std::string group_writable = write("group_writable", good_hex);
        fs::permissions(group_writable, fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_write,
                        fs::perm_options::replace);
        check(!load_secret_file(group_writable, 16, &err) && err.find("0600 or 0400") != std::string::npos,
              "a group-writable secret file is refused");
        const std::string owner_only = write("owner_only", good_hex);
        fs::permissions(owner_only, fs::perms::owner_read, fs::perm_options::replace);
        check(load_secret_file(owner_only, 16, &err).has_value(), "mode 0400 is fine");
        const std::string owner_executable = write("owner_executable", good_hex);
        fs::permissions(owner_executable, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                        fs::perm_options::replace);
        check(!load_secret_file(owner_executable, 16, &err) && err.find("0600 or 0400") != std::string::npos,
              "an owner-executable secret file with mode 0700 is refused");
        const std::string owner_write_only = write("owner_write_only", good_hex);
        fs::permissions(owner_write_only, fs::perms::owner_write, fs::perm_options::replace);
        check(!load_secret_file(owner_write_only, 16, &err) && err.find("0600 or 0400") != std::string::npos,
              "an owner-write-only secret file with mode 0200 is refused");
        const std::string owner_setuid = write("owner_setuid", good_hex);
        fs::permissions(owner_setuid, fs::perms::owner_read | fs::perms::owner_write | fs::perms::set_uid,
                        fs::perm_options::replace);
        check(!load_secret_file(owner_setuid, 16, &err) && err.find("0600 or 0400") != std::string::npos,
              "a secret file with the set-user-ID bit is refused");
        const std::string owner_setgid = write("owner_setgid", good_hex);
        fs::permissions(owner_setgid, fs::perms::owner_read | fs::perms::owner_write | fs::perms::set_gid,
                        fs::perm_options::replace);
        check(!load_secret_file(owner_setgid, 16, &err) && err.find("0600 or 0400") != std::string::npos,
              "a secret file with the set-group-ID bit is refused");
        const std::string owner_sticky = write("owner_sticky", good_hex);
        fs::permissions(owner_sticky, fs::perms::owner_read | fs::perms::owner_write | fs::perms::sticky_bit,
                        fs::perm_options::replace);
        check(!load_secret_file(owner_sticky, 16, &err) && err.find("0600 or 0400") != std::string::npos,
              "a secret file with the sticky bit is refused");
        const std::string symlink_file = (dir / "secret_symlink").string();
        std::error_code symlink_error;
        fs::create_symlink(owner_only, symlink_file, symlink_error);
        check(!symlink_error, "create secret-file symlink fixture");
        if (!symlink_error)
            check(!load_secret_file(symlink_file, 16, &err),
                  "a symlink secret file is refused even when its target is owner-only");
        const std::string symlink_directory = (dir / "secret_directory_symlink").string();
        std::error_code directory_symlink_error;
        fs::create_directory_symlink(dir, symlink_directory, directory_symlink_error);
        check(!directory_symlink_error, "create secret-file parent-directory symlink fixture");
        if (!directory_symlink_error)
            check(!load_secret_file((fs::path(symlink_directory) / "owner_only").string(), 16, &err),
                  "a secret file beneath a symlinked parent directory is refused");
        const std::string fifo_file = (dir / "secret_fifo").string();
        const int fifo_result = ::mkfifo(fifo_file.c_str(), 0600);
        check(fifo_result == 0, "create secret-file FIFO fixture");
        if (fifo_result == 0)
            check(!load_secret_file(fifo_file, 16, &err) && err.find("not a regular file") != std::string::npos,
                  "a FIFO secret file is rejected without waiting for a writer");
#else
        const std::string symlink_target = write("symlink_target", good_hex);
        const std::string symlink_file = (dir / "secret_symlink").string();
        std::error_code symlink_error;
        fs::create_symlink(symlink_target, symlink_file, symlink_error);
        check(!symlink_error, "create Windows secret-file symlink fixture");
        if (!symlink_error)
            check(!load_secret_file(symlink_file, 16, &err),
                  "a Windows reparse-point secret file is refused");
        const std::string symlink_directory = (dir / "secret_directory_symlink").string();
        std::error_code directory_symlink_error;
        fs::create_directory_symlink(dir, symlink_directory, directory_symlink_error);
        check(!directory_symlink_error, "create Windows secret-file parent-directory symlink fixture");
        if (!directory_symlink_error)
            check(!load_secret_file((fs::path(symlink_directory) / "symlink_target").string(), 16, &err),
                  "a Windows secret file beneath a reparse-point parent directory is refused");
        const fs::path nested_parent = dir / "secret_real_parent";
        std::error_code nested_directory_error;
        fs::create_directory(nested_parent, nested_directory_error);
        check(!nested_directory_error, "create real nested parent for Windows ancestor-reparse fixture");
        if (!nested_directory_error) {
            const fs::path nested_target = nested_parent / "nested_target";
            std::ofstream(nested_target, std::ios::binary) << good_hex;
            check(load_secret_file(nested_target.string(), 16, &err).has_value(),
                  "a Windows secret file beneath a real nested parent directory is accepted");
            check(!directory_symlink_error &&
                      !load_secret_file((fs::path(symlink_directory) / nested_parent.filename() / nested_target.filename()).string(), 16, &err),
                  "a Windows secret file is refused when a reparse point is above its real immediate parent");
        }
#endif
        // environment
        auto set_env = [](const char* name, const char* value) {
#ifdef _WIN32
            _putenv_s(name, value ? value : "");
#else
            if (value) setenv(name, value, 1); else unsetenv(name);
#endif
        };
        check(!secret_from_environment(nullptr, 16, &err).has_value() &&
                  err.find("name is empty") != std::string::npos,
              "a null environment-variable name is rejected");
        check(!secret_from_environment("", 16, &err).has_value() &&
                  err.find("name is empty") != std::string::npos,
              "an empty environment-variable name is rejected");
        check(!secret_from_environment("DWE=TEST_SECRET", 16, &err).has_value() &&
                  err.find("name contains") != std::string::npos,
              "an environment-variable name containing equals is rejected");
        set_env("DWE_TEST_SECRET", nullptr);
        check(!secret_from_environment("DWE_TEST_SECRET", 16, &err).has_value() && err.empty(), "an unset variable is not an error");
        set_env("DWE_TEST_SECRET", good_hex.c_str());
        check(!secret_from_environment("DWE_TEST_SECRET", impossible_minimum, &err) &&
                  err.find("4096-byte maximum") != std::string::npos,
              "a set environment secret with an impossible minimum is rejected without diagnostic overflow");
        const auto env_ok = secret_from_environment("DWE_TEST_SECRET", 16, &err);
        check(env_ok && env_ok->size() == 32, "a secret in the environment loads");
        set_env("DWE_TEST_SECRET", "abcd");
        check(!secret_from_environment("DWE_TEST_SECRET", 16, &err).has_value() && !err.empty(), "a malformed or short secret in the environment is an error");
        set_env("DWE_TEST_SECRET", nullptr);
        fs::remove_all(dir);
    }

    // ------------------------------------------------------------------ the OS random source
    {
        std::vector<std::uint8_t> a(4096), b(4096);
        check(os_random(a.data(), a.size()) && os_random(b.data(), b.size()), "the OS random source works");
        check(a != b, "two draws differ");
        std::size_t ones = 0;
        for (const auto byte : a) for (int bit = 0; bit < 8; ++bit) ones += (byte >> bit) & 1;
        check(ones > a.size() * 8 * 45 / 100 && ones < a.size() * 8 * 55 / 100, "the output is roughly bit-balanced");
        std::vector<std::uint8_t> big(1 << 20);
        check(os_random(big.data(), big.size()) && std::count(big.begin(), big.end(), 0) < 5000, "a 1 MiB request is filled completely (not zero-padded)");
        check(os_random(nullptr, 0), "a zero-length request is a success");
    }

    if (failures == 0) std::cout << "All DWE key management tests passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
