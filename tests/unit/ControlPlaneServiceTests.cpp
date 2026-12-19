#include "dwe/world/ControlPlaneService.h"

#include <chrono>
#include <iostream>
#include <memory>
#include <thread>

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    dwe::world::ControlPlaneService no_manager(nullptr);
    check(!no_manager.start(), "service rejects a missing control-plane manager");
    check(!no_manager.running(), "failed start leaves service stopped");
    check(!no_manager.connect_peer("127.0.0.1", 9000,
                                   dwe::world::ServerID{1}),
          "commands are rejected before service start");
    check(no_manager.drain_events(8).empty(), "empty service has no events");

    dwe::world::OpenSslMtlsPeerRegistry registry;
    dwe::world::MtlsServerIdentityMap identities;
    auto make_manager = [&] {
        return std::make_unique<dwe::world::OpenSslMtlsControlPlane>(
            nullptr, registry, identities);
    };

    dwe::world::ControlPlaneServiceLimits invalid_limits;
    invalid_limits.command_capacity = 8;
    invalid_limits.event_capacity = 8;
    dwe::world::ControlPlaneService invalid(
        make_manager(), invalid_limits);
    check(!invalid.start(), "event capacity below worst-case reservation is rejected");

    dwe::world::ControlPlaneService service(make_manager());
    check(service.start(), "service starts with a valid manager and resource budget");
    check(service.running(), "service reports running after start");
    check(!service.start(), "service rejects a duplicate start");
    service.stop();
    check(!service.running(), "service reports stopped after join");
    check(!service.start(), "stopped service is terminal and cannot restart");

    dwe::world::ControlPlaneServiceLimits tiny_command_budget;
    tiny_command_budget.max_command_bytes = 1;
    dwe::world::ControlPlaneService byte_bounded(
        make_manager(), tiny_command_budget);
    check(byte_bounded.start(), "service starts with a non-zero command byte budget");
    check(!byte_bounded.connect_peer("127.0.0.1", 9000,
                                     dwe::world::ServerID{1}),
          "reject connect command exceeding aggregate byte budget");
    check(!byte_bounded.queue(1, dwe::world::ServerControlFrame{}),
          "reject frame command exceeding aggregate byte budget");
    byte_bounded.stop();

    dwe::world::ControlPlaneService stopped_before_start(make_manager());
    stopped_before_start.stop();
    check(!stopped_before_start.start(), "stop before start makes service terminal");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Control plane service tests: PASS\n";
    return failures ? 1 : 0;
}
