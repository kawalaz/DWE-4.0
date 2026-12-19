// Resilience of the whole system (real Server and ClientConnections on the simulated network) against an
// attacker that forges source addresses: a victim whose address is forged, a flood of forged Hellos while
// new clients connect, the CPU guard, and secret rotation under live traffic.
#include "../common/SimWorld.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <utility>

using namespace dwe::core;
using namespace dwe::network;
using dwe::testing::World;
using std::chrono::milliseconds;
using std::chrono::seconds;

namespace {
int failures = 0;
void check(bool condition, const std::string& message) {
    static const bool verbose = std::getenv("DWE_TEST_VERBOSE") != nullptr;
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    } else if (verbose) {
        std::cout << "  ok: " << message << '\n';
    }
}

struct Rng {
    std::uint64_t s;
    explicit Rng(std::uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ULL + 12345) {}
    std::uint64_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
};

ImpairmentConfig lan() {
    ImpairmentConfig c;
    c.latency = milliseconds(20);
    return c;
}
std::vector<std::uint8_t> wire(const Packet& p) {
    std::vector<std::uint8_t> bytes;
    serialize(p, bytes);
    return bytes;
}
std::vector<std::uint8_t> forged_session_packet(MessageType type, std::vector<std::uint8_t> inner, Rng& rng) {
    Packet p;
    p.type = type;
    p.sequence = static_cast<std::uint32_t>(rng.next());
    p.payload = std::move(inner);
    for (std::size_t i = 0; i < kTrailerSize; ++i) p.payload.push_back(static_cast<std::uint8_t>(rng.next()));
    return wire(p);
}
std::vector<std::uint8_t> forged_hello(Rng& rng) {
    HelloMessage h;
    h.nonce = rng.next() | 1;
    Packet p;
    p.type = MessageType::Hello;
    p.sequence = 1;
    encode_hello_payload(h, p.payload);
    return wire(p);
}
std::string forged_address(Rng& rng) {
    return "172." + std::to_string(16 + rng.next() % 16) + "." + std::to_string(rng.next() % 256) + "." + std::to_string(1 + rng.next() % 250);
}
}

int main() {
    // ----------------------------------------------------------------------------------------------------
    // A victim whose address the attacker forges (20 000 forged packets/s for 10 s). With a per-endpoint limit
    // in front of the tag check (0.4.0) the forgeries used up the victim's own budget and starved it.
    {
        World w(lan(), 1, /*rate_limits=*/true);
        w.workload_defaults.max_per_channel = 100;
        w.workload_defaults.reliable_hz = 10;
        w.workload_defaults.input_hz = 20;
        w.workload_defaults.snapshot_hz = 10;
        auto& victim = w.add_client();
        w.run_for(seconds(1));
        check(victim.connected(), "victim connected");
        const SessionId sid = victim.session_id();
        const std::string addr = w.transports[0]->address();
        const std::uint16_t port = w.transports[0]->local_port();
        Rng rng(3);
        std::vector<std::uint8_t> ping_inner, data_inner, ack_inner;
        encode_session_id(sid, ping_inner);
        encode_channel_payload(ChannelMessage{sid, ChannelId::Control, std::vector<std::uint8_t>(32, 0xEE)}, data_inner);
        encode_ack_payload(AckMessage{sid, {{ChannelId::Control, 9999, 0}}}, ack_inner);
        for (int ms = 0; ms < 10000; ++ms) {
            for (int k = 0; k < 7; ++k) w.net.inject(addr, port, "10.0.0.1", 27015, forged_session_packet(MessageType::Ping, ping_inner, rng));
            for (int k = 0; k < 7; ++k) w.net.inject(addr, port, "10.0.0.1", 27015, forged_session_packet(MessageType::ChannelData, data_inner, rng));
            for (int k = 0; k < 6; ++k) w.net.inject(addr, port, "10.0.0.1", 27015, forged_session_packet(MessageType::Ack, ack_inner, rng));
            w.step();
        }
        w.run_for(seconds(10));
        const auto& ms = w.server->connections().stats();
        check(victim.connected() && w.server->connections().has_session(sid), "200000 forged packets naming the victim: its session is intact");
        check(w.workloads[0]->reliable_complete() && w.workloads[0]->channel(ChannelId::Control).sent == 100 && w.violations() == 0,
              "...and its own traffic completed exactly once, in order");
        check(ms.tag_failures >= 190000, "the forgeries were rejected on the tag (" + std::to_string(ms.tag_failures) + ")");
        check(ms.verification_shed == 0, "the global CPU guard was not even needed at this rate");
        check(ms.session_rate_limited < 50, "the victim's own session budget was not consumed by the forgeries (" + std::to_string(ms.session_rate_limited) + " of its own packets limited)");
    }

    // ----------------------------------------------------------------------------------------------------
    // 700 000 forged Hellos per second for 3 seconds while new clients are connecting. In 0.4.0 the limiter
    // tables filled up and new endpoints were refused before the cookie was even looked at.
    {
        World w(lan(), 2, /*rate_limits=*/true);
        w.workload_defaults.max_per_channel = 100;
        w.workload_defaults.reliable_hz = 10;
        w.workload_defaults.input_hz = 20;
        w.workload_defaults.snapshot_hz = 10;
        for (int i = 0; i < 5; ++i) w.add_client();
        w.run_for(seconds(1));
        check(w.all_connected(), "5 clients connected before the attack");

        w.client_defaults.connect_timeout = seconds(60);
        w.workload_defaults.max_per_channel = 0;
        w.workload_defaults.reliable_hz = w.workload_defaults.input_hz = w.workload_defaults.snapshot_hz = 0;
        Rng rng(4);
        std::uint64_t injected = 0;
        int next_new_client = 0;
        const std::size_t first_new = w.clients.size();
        for (int ms = 0; ms < 3000; ++ms) {
            for (int k = 0; k < 700; ++k) {
                w.net.inject(forged_address(rng), static_cast<std::uint16_t>(1024 + rng.next() % 60000), "10.0.0.1", 27015, forged_hello(rng));
                ++injected;
            }
            if (ms % 100 == 0 && next_new_client < 30) { w.add_client(); ++next_new_client; }   // 30 legitimate newcomers during the flood
            w.step();
        }
        const TimePoint deadline = w.net.now() + seconds(60);
        while (w.net.now() < deadline && !w.all_connected()) w.step();
        check(injected == 2100000, "2.1 million forged Hellos were injected");
        check(w.all_connected() && w.clients.size() == 35, "all 30 legitimate newcomers connected despite the flood (and the 5 originals stayed connected)");
        std::vector<double> connect_ms;
        for (std::size_t i = first_new; i < w.clients.size(); ++i) connect_ms.push_back(std::chrono::duration<double, std::milli>(w.clients[i]->stats().handshake_latency).count());
        std::sort(connect_ms.begin(), connect_ms.end());
        std::cout << "  (handshake latency of the newcomers during the flood: median " << connect_ms[connect_ms.size() / 2] << " ms, worst " << connect_ms.back() << " ms)\n";
        check(w.server->connections().stats().sessions_created == 35 && w.server->connections().active_sessions() == 35, "the flood created no session: exactly the 35 real ones exist");
        check(w.server->connections().tracked_endpoints() <= 35, "per-endpoint limiter state exists only for verified clients (" + std::to_string(w.server->connections().tracked_endpoints()) + ")");
        // the originals worked throughout (give them time to finish their 100 messages per channel)
        w.run_for(seconds(12));
        bool originals_ok = true;
        for (std::size_t i = 0; i < 5; ++i) {
            originals_ok = originals_ok && w.workloads[i]->violations() == 0 && w.workloads[i]->channel(ChannelId::Control).sent == 100 && w.workloads[i]->reliable_complete();
        }
        check(originals_ok, "the 5 original clients kept exchanging reliable traffic exactly once, in order, across the flood");
    }

    // ----------------------------------------------------------------------------------------------------
    // The CPU guard: forged session packets beyond the verification budget are shed UNVERIFIED, so the number of
    // tag checks is bounded no matter how hard the attacker pushes.
    {
        World w(lan(), 3, true, 4096, [](ServerConfig& c) { c.connection.rate.verify_global = {20000.0, 5000.0, true}; });
        w.workload_defaults.max_per_channel = 20;
        w.workload_defaults.reliable_hz = 5;
        w.workload_defaults.input_hz = w.workload_defaults.snapshot_hz = 0;
        auto& victim = w.add_client();
        w.run_for(seconds(1));
        const SessionId sid = victim.session_id();
        const std::string addr = w.transports[0]->address();
        const std::uint16_t port = w.transports[0]->local_port();
        Rng rng(5);
        std::vector<std::uint8_t> ping_inner;
        encode_session_id(sid, ping_inner);
        const auto verified_before = w.server->connections().stats().tag_failures;
        for (int ms = 0; ms < 3000; ++ms) {
            for (int k = 0; k < 200; ++k) w.net.inject(addr, port, "10.0.0.1", 27015, forged_session_packet(MessageType::Ping, ping_inner, rng));   // 200 000 / s
            w.step();
        }
        const auto checked = w.server->connections().stats().tag_failures - verified_before;
        const auto shed = w.server->connections().stats().verification_shed;
        check(checked <= 20000 * 3 + 5000 + 2000, "CPU guard: at most about budget x time forged packets were tag-checked (" + std::to_string(checked) + " of 600000)");
        check(shed > 500000, "the rest were shed before any cryptography (" + std::to_string(shed) + ")");
        w.run_for(seconds(20));   // the attack is over
        auto& fresh = w.add_client();
        w.run_for(seconds(5));
        check(fresh.connected(), "after the attack a new client connects normally");
        check(victim.state() == ClientState::Connected || victim.state() == ClientState::Failed, "the victim either recovered or failed cleanly (it shared the verification budget with the flood)");
    }

    // ----------------------------------------------------------------------------------------------------
    // Secret rotation under live traffic: every client that connects while the cookie secret keeps rotating succeeds.
    {
        World w(lan(), 4, false, 4096, [](ServerConfig& c) { c.connection.security.cookie_secret_lifetime = seconds(30); });
        w.workload_defaults = WorkloadConfig{0, 0, 0, 32, 0};
        w.use_workloads = false;
        for (int i = 0; i < 90; ++i) { w.add_client(); w.run_for(seconds(1)); }
        w.run_for(seconds(3));
        check(w.all_connected() && w.clients.size() == 90, "90 clients connected over 90 s while the cookie secret rotated");
        check(w.server->connections().stats().cookie_secret_rotations >= 2, "the secret rotated several times (" + std::to_string(w.server->connections().stats().cookie_secret_rotations) + ")");
        check(w.server->connections().stats().cookie_failures == 0, "no cookie was refused because of a rotation");
    }

    // ----------------------------------------------------------------------------------------------------
    // Login credentials do not linger in the client after the login.
    {
        const std::vector<std::uint8_t> secret(32, 0x55);
        TokenAuthenticator::Config tc;
        tc.secret = secret;
        auto auth = std::make_shared<TokenAuthenticator>(tc);
        World w(lan(), 5, false, 4096, [&](ServerConfig& c) { c.connection.security.authenticator = auth; });
        w.use_workloads = false;
        auto& c = w.add_client(TokenAuthenticator::issue(secret, 9, static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()) + 600, 1));
        check(c.has_credentials(), "the client holds its token while connecting");
        w.run_for(seconds(1));
        check(c.connected() && c.player_id() == 9, "logged in");
        check(!c.has_credentials(), "the token was wiped from the client as soon as the login succeeded");
    }

    if (failures == 0) std::cout << "All DWE resilience integration tests passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
