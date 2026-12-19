#include "dwe/world/ControlPlaneService.h"

#include <iostream>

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

    dwe::world::ControlPlaneServiceLimits invalid_limits;
    invalid_limits.command_capacity = 8;
    invalid_limits.event_capacity = 8;
    dwe::world::ControlPlaneService invalid(nullptr, invalid_limits);
    check(!invalid.start(), "invalid event budget is rejected");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Control plane service tests: PASS\n";
    return failures ? 1 : 0;
}
