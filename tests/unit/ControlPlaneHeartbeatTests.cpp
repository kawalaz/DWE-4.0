#include "dwe/world/ControlPlaneHeartbeat.h"

#include <chrono>
#include <cstdint>
#include <iostream>

int main() {
    using namespace std::chrono_literals;
    using Monitor = dwe::world::ControlPlaneHeartbeatMonitor;
    using Result = dwe::world::ControlPlaneHeartbeatFrameResult;
    int failures = 0;
    const auto check = [&failures](bool condition, const char* message) {
        if (!condition) {
            ++failures;
            std::cerr << "FAIL: " << message << '\n';
        }
    };

    dwe::world::ControlPlaneHeartbeatLimits limits;
    limits.interval = 10ms;
    limits.timeout = 30ms;
    limits.max_peers = 2;
    Monitor monitor(limits);
    const auto start = Monitor::Clock::time_point{} + 1s;
    check(monitor.valid(), "valid heartbeat limits accepted");
    check(monitor.authenticated(7, dwe::world::ServerID{7}, start),
          "authenticated peer registered");
    check(monitor.authenticated(7, dwe::world::ServerID{7}, start + 1ms),
          "re-registering the same session and identity is idempotent");
    check(!monitor.authenticated(7, dwe::world::ServerID{70}, start + 1ms),
          "an existing session cannot be rebound to a different server identity");
    check(monitor.authenticated(8, dwe::world::ServerID{8}, start),
          "second peer fits capacity");
    check(!monitor.authenticated(9, dwe::world::ServerID{9}, start),
          "peer capacity is bounded");
    monitor.disconnected(8);

    auto actions = monitor.poll(start + 9ms);
    check(actions.empty(), "no ping before interval");
    actions = monitor.poll(start + 10ms);
    check(actions.size() == 1 && actions[0].session == 7 &&
          !actions[0].timed_out, "ping emitted at interval");
    const auto ping = actions.empty() ? dwe::world::ServerControlFrame{} : actions[0].frame;

    auto bad_pong = ping;
    bad_pong.payload[0] = 1;
    bad_pong.payload[8] ^= 0x01;
    check(monitor.on_frame(7, bad_pong, nullptr, start + 11ms) == Result::Invalid,
          "unknown pong sequence is rejected");

    check(monitor.authenticated(8, dwe::world::ServerID{8}, start + 11ms),
          "peer can be registered for inbound ping handling");
    auto remote_ping = ping;
    remote_ping.payload[0] = 0;
    remote_ping.payload[8] = 5;
    dwe::world::ServerControlFrame pong;
    auto malformed_ping = remote_ping;
    malformed_ping.payload.pop_back();
    check(monitor.on_frame(8, malformed_ping, &pong, start + 12ms) == Result::Invalid,
          "malformed heartbeat payload length is rejected");
    check(monitor.on_frame(8, remote_ping, &pong, start + 12ms) == Result::PongRequired,
          "incoming ping requests a pong");
    check(monitor.on_frame(8, remote_ping, &pong, start + 12ms) == Result::Invalid,
          "replayed ping sequence is rejected");
    auto stale_ping = remote_ping;
    stale_ping.payload[8] = 4;
    check(monitor.on_frame(8, stale_ping, &pong, start + 12ms) == Result::Invalid,
          "older ping sequence is rejected after a newer sequence");
    check(pong.kind == dwe::world::ServerControlFrameKind::Heartbeat &&
          pong.payload.size() == 9 && pong.payload[0] == 1,
          "pong has bounded fixed-size payload");
    monitor.disconnected(8);

    auto remote_pong = ping;
    remote_pong.payload[0] = 1;
    check(monitor.on_frame(7, remote_pong, nullptr, start + 13ms) == Result::PongAccepted,
          "matching pong clears outstanding heartbeat");
    check(monitor.poll(start + 22ms).empty(),
          "healthy peer does not immediately receive another ping");

    actions = monitor.poll(start + 23ms);
    check(actions.size() == 1 && !actions[0].timed_out,
          "next heartbeat is scheduled after successful pong");
    auto late_pong = actions.empty() ? dwe::world::ServerControlFrame{} : actions[0].frame;
    late_pong.payload[0] = 1;
    check(monitor.on_frame(7, late_pong, nullptr, start + 53ms) == Result::TimedOut,
          "matching pong received at the deadline is rejected as a timeout");
    check(monitor.poll(start + 53ms).empty(),
          "late pong latches timeout without requiring a later poll");
    check(monitor.on_frame(7, late_pong, nullptr, start + 54ms) == Result::Invalid,
          "a timed-out peer cannot submit another heartbeat frame");
    check(!monitor.authenticated(7, dwe::world::ServerID{7}, start + 54ms),
          "a timed-out session cannot be re-registered in place");
    check(monitor.on_frame(7, remote_pong, nullptr, start + 54ms) == Result::Invalid,
          "late pong cannot revive a timed-out peer");
    monitor.disconnected(7);
    check(monitor.peer_count() == 0, "disconnect releases monitor state");

    dwe::world::ControlPlaneHeartbeatLimits invalid;
    invalid.timeout = invalid.interval;
    check(!Monitor(invalid).valid(), "timeout must exceed heartbeat interval");
    invalid.timeout = std::chrono::milliseconds::max();
    check(!Monitor(invalid).valid(), "timeout must fit the monotonic clock range");

    if (failures == 0) std::cout << "Control plane heartbeat tests: PASS\n";
    return failures == 0 ? 0 : 1;
}
