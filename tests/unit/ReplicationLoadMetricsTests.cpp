#include "dwe/world/ReplicationLoadMetrics.h"

#include <cstdlib>
#include <iostream>

using namespace dwe::world;
using namespace std::chrono_literals;

int main() {
    int failures = 0;
    const auto check = [&](bool value, const char* message) {
        if (!value) {
            std::cerr << "FAIL: " << message << '\n';
            ++failures;
        }
    };

    ReplicationLoadMetrics::Config config;
    config.slow_queue_bytes = 1024;
    config.slow_queue_batches = 2;
    config.slow_ack_latency_ms = 100.0;
    config.slow_consecutive_timeouts = 2;
    ReplicationLoadMetrics metrics(config);
    const auto start = ReplicationLoadMetrics::Clock::now();

    check(!metrics.add_client(0), "zero client id rejected");
    check(metrics.add_client(7), "client registered");
    check(!metrics.add_client(7), "duplicate client rejected");
    check(!metrics.record_enqueued(99, 10), "unknown client enqueue rejected");
    check(metrics.record_enqueued(7, 400), "first batch queued");
    check(metrics.record_enqueued(7, 500), "second batch queued");
    auto state = metrics.snapshot(7);
    check(state && state->queued_batches == 2 && state->queued_bytes == 900,
          "queue depth and bytes tracked");
    check(metrics.is_slow(7), "queue batch high-water mark detects slow client");
    check(metrics.record_dequeued(7, 400), "dequeue recorded");
    check(metrics.record_dequeued(7, 500), "second dequeue recorded");
    check(!metrics.record_dequeued(7, 1), "queue underflow rejected");

    check(metrics.record_sent(7, start), "first send timestamp recorded");
    check(metrics.record_sent(7, start + 10ms), "second send timestamp recorded");
    const auto first_ack = metrics.record_acknowledged(7, start + 50ms);
    check(first_ack && *first_ack == 50.0, "ACK latency measured FIFO");
    const auto second_ack = metrics.record_acknowledged(7, start + 110ms);
    check(second_ack && *second_ack == 100.0, "second ACK latency measured");
    state = metrics.snapshot(7);
    check(state && state->batches_sent == 2 && state->batches_acknowledged == 2 &&
          state->outstanding_batches == 0, "sent, ACK and outstanding counters consistent");
    check(state && state->ewma_ack_latency_ms > 50.0 &&
          state->ewma_ack_latency_ms < 100.0, "ACK latency EWMA updated");
    check(metrics.is_slow(7), "high ACK latency detects slow client");

    check(metrics.record_sent(7, start + 200ms), "timeout send recorded");
    check(metrics.record_retry(7), "retry counter incremented");
    check(metrics.record_ack_timeout(7), "first ACK timeout recorded");
    check(metrics.record_sent(7, start + 300ms), "second timeout send recorded");
    check(metrics.record_ack_timeout(7), "second ACK timeout recorded");
    state = metrics.snapshot(7);
    check(state && state->retries == 1 && state->ack_timeouts == 2 &&
          state->consecutive_ack_timeouts == 2 && state->outstanding_batches == 0,
          "retry and timeout telemetry tracked");
    check(metrics.is_slow(7), "consecutive ACK timeouts detect slow client");
    check(metrics.remove_client(7), "client metrics removed");
    check(!metrics.snapshot(7) && metrics.client_count() == 0,
          "removed client has no retained telemetry");

    if (failures != 0) {
        std::cerr << failures << " failure(s)\n";
        return EXIT_FAILURE;
    }
    std::cout << "Replication load metrics tests: PASS\n";
    return EXIT_SUCCESS;
}
