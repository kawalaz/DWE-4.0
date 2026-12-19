// Resilience of the admission path (everything that happens BEFORE a sender has proven its address):
// saturation of limiter tables by forged source addresses, exhaustion of a victim's budget by forged
// packets, state and memory bounds, fuzzed input. The same scenarios made the 0.4.0 limiter refuse a
// legitimate new client and starve a victim; here they must not.
#include "dwe/network/ConnectionManager.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>
#include <vector>
#include <tuple>

using namespace std::chrono;
using namespace dwe::core;
using namespace dwe::network;
using Adm = ConnectionManager::Admission;

namespace {
int failures = 0;
void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}
const auto t0 = TimePoint{} + seconds(100);

struct Rng {
    std::uint64_t s;
    explicit Rng(std::uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ULL + 12345) {}
    std::uint64_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; }
};

std::vector<std::uint8_t> hello_datagram(std::uint64_t nonce) {
    HelloMessage h;
    h.nonce = nonce | 1;
    Packet p;
    p.type = MessageType::Hello;
    p.sequence = 1;
    encode_hello_payload(h, p.payload);
    std::vector<std::uint8_t> bytes;
    serialize(p, bytes);
    return bytes;
}
NetworkEndpoint forged_endpoint(std::uint64_t i) {
    return {"172." + std::to_string(16 + (i >> 16) % 16) + "." + std::to_string((i >> 8) % 256) + "." + std::to_string(i % 250 + 1),
            static_cast<std::uint16_t>(1024 + (i * 7919) % 60000)};
}
ConnectionConfig config(std::uint64_t seed = 1) {
    ConnectionConfig c;
    c.security.random = deterministic_random(seed);
    return c;
}
}

int main() {
    // ------------------------------------------------------------------ HashedRateLimiter
    {
        const std::vector<std::uint8_t> key_a(32, 0xA1), key_b(32, 0xB2);
        HashedRateLimiter lim({2.0, 4.0, true}, 1024, key_a);
        check(lim.slots() == 1024, "the table has the configured, fixed size");
        int ok = 0;
        for (int i = 0; i < 10; ++i) ok += lim.allow("10.0.0.1:1000", t0);
        check(ok == 4, "a sender gets exactly its burst");
        check(lim.allow("10.0.0.1:1000", t0 + milliseconds(500)), "...and a token back after refill time");

        // Whatever the number of distinct senders, nothing grows and nothing is refused for lack of room.
        for (std::uint64_t i = 0; i < 300000; ++i) lim.allow("src" + std::to_string(i), t0 + seconds(1));
        check(lim.slots() == 1024, "300000 distinct senders did not change the table size");

        // Salting: pairs of keys that collide under one secret do not (in general) collide under another.
        HashedRateLimiter l1({1.0, 1.0, true}, 256, key_a), l2({1.0, 1.0, true}, 256, key_b);
        std::vector<std::pair<std::string, std::string>> colliding;
        std::vector<std::string> first_seen(256);
        for (int i = 0; i < 20000 && colliding.size() < 400; ++i) {
            const std::string k = "10.1." + std::to_string(i / 250) + "." + std::to_string(i % 250) + ":5000";
            const auto slot = l1.slot_of(k);
            if (!first_seen[slot].empty()) colliding.emplace_back(first_seen[slot], k); else first_seen[slot] = k;
        }
        int still_colliding = 0;
        for (const auto& pair : colliding) still_colliding += l2.slot_of(pair.first) == l2.slot_of(pair.second);
        check(colliding.size() >= 300 && still_colliding <= 8, "collisions are specific to the secret: " + std::to_string(still_colliding) + " of " + std::to_string(colliding.size()) + " colliding pairs collide under another secret (expected ~1/256)");
        check(l1.slot_of("a:1") == l1.slot_of("a:1"), "the slot of a key is stable");
    }

    // ------------------------------------------------------------------ the saturation scenario that broke 0.4.0
    {
        ConnectionManager m(config());
        std::size_t admitted = 0;
        const auto datagram = hello_datagram(7);
        for (std::uint64_t i = 0; i < 70000; ++i) admitted += m.admit_datagram(forged_endpoint(i), datagram, t0) == Adm::Process;
        check(admitted >= 69000, "70000 forged Hellos in one instant: almost all admitted (each is a different sender)");
        const bool legit = m.admit_datagram(NetworkEndpoint{"203.0.113.7", 40000}, datagram, t0) == Adm::Process;
        check(legit, "a legitimate NEW client is still admitted afterwards (0.4.0 refused it: table full)");
        check(m.tracked_endpoints() == 0 && m.active_sessions() == 0 && m.pending_logins() == 0, "no per-sender state was created by the forged Hellos");
    }

    // ------------------------------------------------------------------ sustained floods of forged Hellos
    for (const auto& [rate_pps, seconds_of_flood, min_legit_percent] : std::vector<std::tuple<std::uint64_t, int, int>>{{200000, 2, 90}, {1000000, 1, 0}}) {
        ConnectionManager m(config(2));
        const auto datagram = hello_datagram(9);
        std::uint64_t legit_total = 0, legit_ok = 0, flood_admitted = 0;
        const std::uint64_t total = rate_pps * static_cast<std::uint64_t>(seconds_of_flood);
        const std::uint64_t legit_every = total / 2000;   // 2000 legitimate first Hellos spread over the flood
        for (std::uint64_t i = 0; i < total; ++i) {
            const auto now = t0 + nanoseconds(static_cast<std::int64_t>(i * 1000000000ULL / rate_pps));
            flood_admitted += m.admit_datagram(forged_endpoint(i), datagram, now) == Adm::Process;
            if (i % legit_every == 0) {
                ++legit_total;
                legit_ok += m.admit_datagram(NetworkEndpoint{"203.0.113." + std::to_string(legit_total % 250 + 1), static_cast<std::uint16_t>(30000 + legit_total)}, datagram, now) == Adm::Process;
            }
        }
        const double legit_percent = 100.0 * static_cast<double>(legit_ok) / static_cast<double>(legit_total);
        check(legit_percent >= min_legit_percent, "flood of " + std::to_string(rate_pps) + " forged Hellos/s: legitimate first Hellos admitted " + std::to_string(legit_percent) + "% (>= " + std::to_string(min_legit_percent) + "%)");
        if (min_legit_percent == 0) check(legit_ok > 0, "even at 1 million forged Hellos/s some legitimate Hellos get through (" + std::to_string(legit_ok) + ")");
        check(m.tracked_endpoints() == 0 && m.active_sessions() == 0, "state after " + std::to_string(total) + " forged Hellos: none");
        (void)flood_admitted;
    }

    // ------------------------------------------------------------------ a victim of address forgery
    {
        ConnectionConfig cfg = config(3);
        cfg.rate.verify_global = {500000.0, 1000000.0, true};  // the default CPU guard
        ConnectionManager m(cfg);
        // establish a session for the victim
        const NetworkEndpoint victim{"198.51.100.9", 50000};
        HelloMessage h; h.nonce = 5; Packet hp; hp.type = MessageType::Hello; hp.sequence = 1; encode_hello_payload(h, hp.payload);
        auto challenge = m.process(hp, victim, t0);
        ChallengeMessage ch; decode_challenge_payload(challenge.response->payload, ch);
        h.cookie.assign(ch.cookie.begin(), ch.cookie.end()); hp.payload.clear(); encode_hello_payload(h, hp.payload);
        check(m.process(hp, victim, t0).session_created, "the victim has a session");
        Packet ping; ping.type = MessageType::Ping; ping.payload = std::vector<std::uint8_t>(8 + kTrailerSize, 1);
        std::vector<std::uint8_t> bytes; serialize(ping, bytes);

        // the attacker forges 20 000 packets/s naming the victim's address; the victim sends 100/s.
        int legit_ok = 0, legit_total = 0;
        for (int ms = 0; ms < 1000; ++ms) {
            for (int k = 0; k < 20; ++k) m.admit_datagram(victim, bytes, t0 + milliseconds(ms));
            if (ms % 10 == 0) { ++legit_total; legit_ok += m.admit_datagram(victim, bytes, t0 + milliseconds(ms)) == Adm::Process; }
        }
        check(legit_ok == legit_total, "under 20000 forged pps naming the victim, ALL " + std::to_string(legit_total) + " genuine packets are admitted (0.4.0: 2 of 100)");

        // Beyond the global verification budget the CPU is protected instead: the number of tag checks is bounded.
        ConnectionConfig small = cfg;
        small.rate.verify_global = {50000.0, 10000.0, true};
        ConnectionManager g(small);
        std::uint64_t processed = 0;
        {
            HelloMessage h2; h2.nonce = 6; Packet p2; p2.type = MessageType::Hello; p2.sequence = 1; encode_hello_payload(h2, p2.payload);
            auto c2 = g.process(p2, victim, t0);
            ChallengeMessage ch2; decode_challenge_payload(c2.response->payload, ch2);
            h2.cookie.assign(ch2.cookie.begin(), ch2.cookie.end()); p2.payload.clear(); encode_hello_payload(h2, p2.payload);
            g.process(p2, victim, t0);
        }
        const std::uint64_t flood = 400000;   // 400k forged packets in 2 s = 200k pps against a 50k/s budget
        for (std::uint64_t i = 0; i < flood; ++i) processed += g.admit_datagram(victim, bytes, t0 + nanoseconds(static_cast<std::int64_t>(i * 5000))) == Adm::Process;
        check(processed <= 50000 * 2 + 10000 + 100, "CPU guard: at most budget x time + burst tag verifications were let through (" + std::to_string(processed) + " of " + std::to_string(flood) + ")");
        check(g.stats().verification_shed == flood - processed, "the shed packets are counted");
    }

    // ------------------------------------------------------------------ everything else costs nothing
    {
        ConnectionManager m(config(4));
        Rng rng(5);
        std::uint64_t admitted = 0;
        for (int i = 0; i < 1000000; ++i) {
            std::vector<std::uint8_t> d(12 + rng.next() % 60);
            for (auto& b : d) b = static_cast<std::uint8_t>(rng.next());
            if (rng.next() % 2) { d[0] = 'D'; d[1] = 'W'; d[2] = 'E'; d[3] = '1'; d[4] = kProtocolVersion; d[5] = static_cast<std::uint8_t>(rng.next() % 12); }
            if (d[5] == static_cast<std::uint8_t>(MessageType::Hello)) continue;   // Hellos are tested above
            admitted += m.admit_datagram(forged_endpoint(rng.next()), d, t0 + microseconds(i)) == Adm::Process;
        }
        check(admitted == 0, "1000000 random datagrams that are not Hellos from unknown endpoints: none admitted");
        check(m.tracked_endpoints() == 0 && m.active_sessions() == 0, "...and no state at all");
        const auto st = m.stats();
        check(st.dropped_malformed + st.dropped_unsolicited > 900000, "they were dropped as malformed or unsolicited");
    }

    if (failures == 0) std::cout << "All DWE admission resilience tests passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
