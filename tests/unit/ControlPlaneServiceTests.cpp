#include "dwe/world/ControlPlaneService.h"

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

int main() {
    std::atomic<int> failures{0};
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    dwe::world::ControlPlaneService no_manager(nullptr);
    check(!no_manager.start(), "service rejects a missing control-plane manager");
    check(!no_manager.running(), "failed start leaves service stopped");
    check(!no_manager.connect_peer("127.0.0.1", 9000,
                                   dwe::world::ServerID{1}),
          "commands are rejected before service start");
    check(no_manager.health().command_admission_rejections == 1,
          "health counts commands rejected by lifecycle admission");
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

    dwe::world::ControlPlaneServiceLimits invalid_rotation_grace;
    invalid_rotation_grace.tls_rotation_grace_period = std::chrono::minutes(6);
    dwe::world::ControlPlaneService invalid_rotation(
        make_manager(), invalid_rotation_grace);
    check(!invalid_rotation.start(),
          "service rejects an excessive TLS rotation grace period");

    dwe::world::ControlPlaneService service(make_manager());
    check(service.start(), "service starts with a valid manager and resource budget");
    check(service.running(), "service reports running after start");
    const auto running_health = service.health();
    check(running_health.started && !running_health.stopping &&
          !running_health.worker_exited && !running_health.worker_failed,
          "health snapshot reports healthy running worker");
    check(running_health.reconnect_attempts == 0 &&
          running_health.scheduled_retries == 0 &&
          running_health.peers_with_exhausted_retries == 0 &&
          running_health.successful_reauthentications == 0,
          "health snapshot starts with empty reconnect metrics");
    check(service.peer_health().empty(),
          "per-peer health snapshot starts empty");
    check(running_health.queued_commands == 0 &&
          running_health.pending_commands == 0 &&
          running_health.queued_events == 0 &&
          running_health.command_admission_rejections == 0 &&
          running_health.command_execution_rejections == 0 &&
          running_health.event_queue_high_watermark == 0 &&
          running_health.event_bytes_high_watermark == 0,
          "health snapshot starts with empty bounded queues and diagnostics");
    check(!service.queue(1, dwe::world::ServerControlFrame{
              dwe::world::ServerControlFrameKind::Heartbeat, {0, 0, 0, 0, 0, 0, 0, 0, 1}}),
          "host cannot enqueue reserved internal heartbeat frames");
    check(!service.start(), "service rejects a duplicate start");
    service.stop();
    check(!service.running(), "service reports stopped after join");
    const auto stopped_health = service.health();
    check(stopped_health.started && stopped_health.stopped &&
          stopped_health.worker_exited && !stopped_health.worker_failed,
          "health snapshot reports clean terminal shutdown");
    check(stopped_health.pending_commands == 0 &&
          stopped_health.queued_commands == 0,
          "health snapshot reports empty command queue after stop");
    check(stopped_health.uptime.count() >= 0,
          "health snapshot exposes non-negative service uptime");
    check(stopped_health.reconnect_attempts == 0 &&
          stopped_health.successful_reauthentications == 0 &&
          stopped_health.scheduled_retries == 0 &&
          stopped_health.peers_with_exhausted_retries == 0,
          "terminal health snapshot retains counters and clears current retry gauges");
    check(service.peer_health().empty(),
          "terminal service clears per-peer health snapshots");
    check(!service.start(), "stopped service is terminal and cannot restart");

    dwe::world::ControlPlaneService removal_validation(make_manager());
    check(removal_validation.start(), "peer-removal validation service starts");
    check(!removal_validation.remove_peer(dwe::world::ServerID{}),
          "reject empty ServerID before queuing peer removal");
    check(removal_validation.remove_peer(dwe::world::ServerID{99}),
          "accept a syntactically valid asynchronous peer-removal command");
    bool unknown_peer_rejected = false;
    for (int attempt = 0; attempt < 1000 && !unknown_peer_rejected; ++attempt) {
        for (const auto& event : removal_validation.drain_events(8)) {
            if (event.kind == dwe::world::ControlPlaneServiceEventKind::CommandRejected &&
                event.server == dwe::world::ServerID{99} &&
                event.message.find("not registered") != std::string::npos)
                unknown_peer_rejected = true;
        }
        if (!unknown_peer_rejected)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(unknown_peer_rejected,
          "report removal of an unknown desired peer asynchronously");
    removal_validation.stop();

    dwe::world::ControlPlaneService retirement_validation(make_manager());
    check(retirement_validation.start(), "TLS retirement validation service starts");
    check(!retirement_validation.retire_peer(dwe::world::ServerID{}),
          "reject empty ServerID for TLS retirement");
    check(retirement_validation.retire_peer(dwe::world::ServerID{101}),
          "accept a syntactically valid asynchronous TLS retirement command");
    bool retirement_rejected = false;
    for (int attempt = 0; attempt < 1000 && !retirement_rejected; ++attempt) {
        for (const auto& event : retirement_validation.drain_events(8)) {
            if (event.kind == dwe::world::ControlPlaneServiceEventKind::CommandRejected &&
                event.server == dwe::world::ServerID{101} &&
                event.message.find("no authenticated session") != std::string::npos)
                retirement_rejected = true;
        }
        if (!retirement_rejected)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(retirement_rejected,
          "reject graceful retirement when desired peer has no authenticated session");
    retirement_validation.stop();

    dwe::world::ControlPlaneService abort_validation(make_manager());
    check(abort_validation.start(), "inbound transport-abort validation service starts");
    check(!abort_validation.abort_inbound_peer(dwe::world::ServerID{}),
          "reject empty ServerID for inbound transport abort");
    check(abort_validation.abort_inbound_peer(dwe::world::ServerID{102}),
          "accept a syntactically valid asynchronous inbound transport-abort command");
    bool abort_rejected = false;
    for (int attempt = 0; attempt < 1000 && !abort_rejected; ++attempt) {
        for (const auto& event : abort_validation.drain_events(8)) {
            if (event.kind == dwe::world::ControlPlaneServiceEventKind::CommandRejected &&
                event.server == dwe::world::ServerID{102} &&
                event.message.find("no active authenticated session to abort") !=
                    std::string::npos)
                abort_rejected = true;
        }
        if (!abort_rejected)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(abort_rejected,
          "reject inbound transport abort when no authenticated inbound session exists");
    const auto abort_health = abort_validation.health();
    check(abort_health.command_execution_rejections == 1,
          "count rejected inbound transport-abort commands in service health");
    abort_validation.stop();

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
    check(byte_bounded.health().command_admission_rejections == 2,
          "health counts bounded command admission rejections");
    byte_bounded.stop();

    dwe::world::ControlPlaneServiceLimits tiny_desired_budget;
    tiny_desired_budget.max_desired_peer_bytes = 1;
    dwe::world::ControlPlaneService desired_byte_bounded(
        make_manager(), tiny_desired_budget);
    check(desired_byte_bounded.start(),
          "service starts with a non-zero desired endpoint memory budget");
    check(desired_byte_bounded.connect_peer(
              "127.0.0.1", 9000, dwe::world::ServerID{7}),
          "accept desired peer command before worker-side endpoint accounting");
    bool desired_budget_rejected = false;
    for (int attempt = 0; attempt < 1000 && !desired_budget_rejected; ++attempt) {
        for (const auto& event : desired_byte_bounded.drain_events(8)) {
            if (event.kind == dwe::world::ControlPlaneServiceEventKind::CommandRejected &&
                event.server == dwe::world::ServerID{7} &&
                event.message.find("desired outbound endpoint memory budget") !=
                    std::string::npos)
                desired_budget_rejected = true;
        }
        if (!desired_budget_rejected)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(desired_budget_rejected,
          "reject desired peer endpoints that exceed retained endpoint memory budget");
    const auto desired_budget_health = desired_byte_bounded.health();
    check(desired_budget_health.command_execution_rejections == 1 &&
          desired_budget_health.event_queue_high_watermark >= 1 &&
          desired_budget_health.event_bytes_high_watermark > 0,
          "health tracks worker command failures and event queue high-water marks");
    desired_byte_bounded.stop();

    dwe::world::ControlPlaneServiceLimits tiny_event_budget;
    tiny_event_budget.max_event_bytes = 1;
    dwe::world::ControlPlaneService event_byte_bounded(
        make_manager(), tiny_event_budget);
    check(!event_byte_bounded.start(),
          "reject event budget below command and manager reservation");


    dwe::world::ControlPlaneServiceLimits capacity_budget;
    capacity_budget.max_command_bytes = 1024u * 1024u;
    dwe::world::ControlPlaneService capacity_bounded(
        make_manager(), capacity_budget);
    check(capacity_bounded.start(), "service starts with a bounded command memory budget");
    dwe::world::ServerControlFrame preallocated_frame;
    preallocated_frame.payload.reserve(2u * 1024u * 1024u);
    check(!capacity_bounded.queue(1, std::move(preallocated_frame)),
          "reject preallocated frame capacity that exceeds command byte budget");
    capacity_bounded.stop();

    dwe::world::ControlPlaneService stopped_before_start(make_manager());
    stopped_before_start.stop();
    check(!stopped_before_start.start(), "stop before start makes service terminal");

    // Multiple producers submit commands while a separate consumer drains events.
    // Session 1 is not connected, so every accepted frame command deterministically
    // produces CommandRejected rather than depending on network timing.
    dwe::world::ControlPlaneServiceLimits stress_limits;
    stress_limits.command_capacity = 32;
    stress_limits.max_command_bytes = 256u * 1024u;
    stress_limits.event_capacity = 2048;
    dwe::world::ControlPlaneService concurrent(make_manager(), stress_limits);
    check(concurrent.start(), "concurrency service starts");
    constexpr int producer_count = 4;
    constexpr int commands_per_producer = 500;
    std::atomic<int> producers_done{0};
    std::atomic<std::size_t> accepted{0};
    std::atomic<std::size_t> drained{0};
    const auto drain_deadline = std::chrono::steady_clock::now() +
                                std::chrono::seconds(10);
    std::vector<std::thread> producers;
    for (int p = 0; p < producer_count; ++p) {
        producers.emplace_back([&] {
            for (int i = 0; i < commands_per_producer; ++i) {
                if (concurrent.queue(1, dwe::world::ServerControlFrame{}))
                    accepted.fetch_add(1, std::memory_order_relaxed);
                else
                    std::this_thread::yield();
            }
            producers_done.fetch_add(1, std::memory_order_release);
        });
    }
    std::thread consumer([&] {
        while ((producers_done.load(std::memory_order_acquire) != producer_count ||
                drained.load(std::memory_order_relaxed) <
                    accepted.load(std::memory_order_relaxed)) &&
               std::chrono::steady_clock::now() < drain_deadline) {
            auto events = concurrent.drain_events(64);
            for (const auto& event : events) {
                if (event.kind == dwe::world::ControlPlaneServiceEventKind::CommandRejected)
                    drained.fetch_add(1, std::memory_order_relaxed);
                else
                    failures += 1;
            }
            if (events.empty()) std::this_thread::yield();
        }
    });
    for (auto& producer : producers) producer.join();
    while (drained.load(std::memory_order_relaxed) <
               accepted.load(std::memory_order_relaxed) &&
           std::chrono::steady_clock::now() < drain_deadline) {
        auto events = concurrent.drain_events(64);
        for (const auto& event : events) {
            if (event.kind == dwe::world::ControlPlaneServiceEventKind::CommandRejected)
                drained.fetch_add(1, std::memory_order_relaxed);
            else
                check(false, "concurrent queue emits only expected rejection events");
        }
        if (events.empty()) std::this_thread::yield();
    }
    consumer.join();
    check(drained.load() == accepted.load(),
          "all accepted concurrent commands produce one rejection event");
    concurrent.stop();
    check(!concurrent.running(), "concurrent service stops cleanly");

    // Stop while producers are actively submitting. Once stop returns, all new
    // submissions must be rejected and every producer must be able to join.
    dwe::world::ControlPlaneService stopping(make_manager(), stress_limits);
    check(stopping.start(), "shutdown stress service starts");
    std::atomic<int> ready{0};
    std::atomic<bool> begin{false};
    std::vector<std::thread> active_producers;
    for (int p = 0; p < producer_count; ++p) {
        active_producers.emplace_back([&] {
            ready.fetch_add(1, std::memory_order_release);
            while (!begin.load(std::memory_order_acquire)) std::this_thread::yield();
            while (stopping.running()) {
                (void)stopping.queue(1, dwe::world::ServerControlFrame{});
            }
        });
    }
    while (ready.load(std::memory_order_acquire) != producer_count)
        std::this_thread::yield();
    begin.store(true, std::memory_order_release);
    stopping.stop();
    for (auto& producer : active_producers) producer.join();
    check(!stopping.running(), "stop during concurrent submissions joins cleanly");
    check(!stopping.queue(1, dwe::world::ServerControlFrame{}),
          "service rejects submissions after concurrent shutdown");

    // Context replacement is admitted from a producer thread but executed only by
    // the control-plane worker. The caller can release its context reference once
    // the command has been accepted.
    dwe::world::ControlPlaneService rotation(make_manager());
    check(rotation.start(), "context-rotation service starts");
    SSL_CTX* rotated_server_context = SSL_CTX_new(TLS_server_method());
    check(rotated_server_context != nullptr, "create service replacement server context");
    if (rotated_server_context) {
        SSL_CTX_set_verify(rotated_server_context,
            SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
        check(rotation.rotate_tls_contexts(rotated_server_context, nullptr),
              "accept asynchronous TLS context rotation");
        SSL_CTX_free(rotated_server_context);
    }
    bool rotation_completed = false;
    for (int attempt = 0; attempt < 1000 && !rotation_completed; ++attempt) {
        for (const auto& event : rotation.drain_events(8)) {
            if (event.kind == dwe::world::ControlPlaneServiceEventKind::TlsContextsRotated &&
                event.message.find("scheduled graceful retirement") != std::string::npos)
                rotation_completed = true;
        }
        if (!rotation_completed) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    check(rotation_completed,
          "publish successful context rotation without interrupting active sessions");
    rotation.stop();

    if (failures.load()) std::cerr << failures.load() << " failure(s)\n";
    else std::cout << "Control plane service tests: PASS\n";
    return failures ? 1 : 0;
}
