#include "dwe/world/OutboundPeerReconnectPolicy.h"

#include <chrono>
#include <iostream>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    using namespace std::chrono_literals;
    const auto now = OutboundPeerReconnectPolicy::TimePoint{1000ms};

    OutboundPeerReconnectLimits limits;
    limits.initial_delay = 100ms;
    limits.max_delay = 400ms;
    limits.max_attempts = 3;
    limits.jitter_percent = 0;
    OutboundPeerReconnectPolicy policy(limits);
    check(policy.valid(), "accept valid reconnect limits");

    const ServerID first{10};
    const ServerID second{20};
    auto due = policy.schedule_retry(first, now);
    check(due && *due == now + 100ms, "first retry uses initial delay");
    check(policy.scheduled_retry_count() == 1 && policy.exhausted_peer_count() == 0,
          "policy exposes one scheduled retry and no exhausted peers");
    check(policy.retry_count(first) == 1, "first failure increments retry count");
    check(!policy.retry_due(first, now + 99ms), "retry is not due before deadline");
    check(policy.retry_due(first, now + 100ms), "retry becomes due at deadline");
    check(!policy.take_due_retry(first, now + 99ms), "early retry cannot be consumed");
    check(policy.take_due_retry(first, now + 100ms), "due retry is consumed once");
    check(policy.scheduled_retry_count() == 0,
          "consuming a due retry removes it from the scheduled gauge");
    check(!policy.take_due_retry(first, now + 100ms), "consumed retry cannot be dispatched twice");

    due = policy.schedule_retry(first, now);
    check(due && *due == now + 200ms, "second retry doubles delay");
    due = policy.schedule_retry(first, now);
    check(due && *due == now + 400ms, "backoff is capped at maximum delay");
    check(!policy.schedule_retry(first, now), "retry budget exhaustion stops scheduling");
    check(policy.exhausted(first), "exhausted target is reported");
    check(policy.exhausted_peer_count() == 1 && policy.scheduled_retry_count() == 0,
          "policy exposes exhausted peers as a current gauge");
    check(policy.retry_count(first) == 3, "retry count remains bounded");

    auto second_due = policy.schedule_retry(second, now);
    check(second_due && *second_due == now + 100ms,
          "retry state is isolated per server");
    check(policy.scheduled_retry_count() == 1 && policy.exhausted_peer_count() == 1,
          "gauges aggregate independent peer retry states");

    policy.mark_connected(second);
    check(policy.retry_count(second) == 0 && !policy.next_attempt(second),
          "successful authentication resets retry history");
    check(policy.scheduled_retry_count() == 0 && policy.exhausted_peer_count() == 1,
          "authentication clears only the connected peer retry gauge");
    policy.forget(first);
    check(policy.retry_count(first) == 0 && !policy.exhausted(first),
          "forget removes scheduled and exhausted state");

    OutboundPeerReconnectLimits jitter_limits;
    jitter_limits.initial_delay = 1000ms;
    jitter_limits.max_delay = 1000ms;
    jitter_limits.jitter_percent = 20;
    OutboundPeerReconnectPolicy jittered(jitter_limits);
    const auto jitter_a = jittered.schedule_retry(ServerID{101}, now);
    const auto jitter_b = jittered.schedule_retry(ServerID{102}, now);
    check(jitter_a && *jitter_a >= now + 800ms && *jitter_a <= now + 1000ms,
          "jitter stays inside configured lower and upper bounds");
    check(jitter_b && *jitter_b >= now + 800ms && *jitter_b <= now + 1000ms,
          "each peer receives bounded jitter");
    check(jitter_a && jitter_b && *jitter_a != *jitter_b,
          "peer-specific jitter reduces synchronized reconnects");

    OutboundPeerReconnectPolicy default_budget;
    bool default_budget_scheduled = true;
    for (int attempt = 0; attempt < 10; ++attempt)
        default_budget_scheduled =
            default_budget_scheduled && default_budget.schedule_retry(first, now).has_value();
    check(default_budget_scheduled && default_budget.retry_count(first) == 10,
          "default retry policy permits ten scheduled retries");
    check(!default_budget.schedule_retry(first, now) &&
          default_budget.exhausted(first),
          "default retry policy stops after its finite retry budget");

    OutboundPeerReconnectLimits unlimited_limits;
    unlimited_limits.initial_delay = 10ms;
    unlimited_limits.max_delay = 40ms;
    unlimited_limits.max_attempts = 0;
    unlimited_limits.jitter_percent = 0;
    OutboundPeerReconnectPolicy unlimited(unlimited_limits);
    bool unlimited_scheduled = true;
    auto retry_time = now;
    for (int attempt = 0; attempt < 12; ++attempt) {
        const auto due_at = unlimited.schedule_retry(first, retry_time);
        if (!due_at || !unlimited.take_due_retry(first, *due_at)) {
            unlimited_scheduled = false;
            break;
        }
        retry_time = *due_at;
    }
    check(unlimited_scheduled && unlimited.retry_count(first) == 12 &&
          !unlimited.exhausted(first) && unlimited.scheduled_retry_count() == 0,
          "unlimited retries remain schedulable and consumable beyond the default finite budget");

    OutboundPeerReconnectLimits invalid_limits;
    invalid_limits.initial_delay = 0ms;
    OutboundPeerReconnectPolicy invalid(invalid_limits);
    check(!invalid.valid() && !invalid.schedule_retry(first, now),
          "reject invalid retry configuration");

    OutboundPeerReconnectLimits unrepresentable_limits;
    unrepresentable_limits.initial_delay = 1ms;
    unrepresentable_limits.max_delay = std::chrono::milliseconds::max();
    OutboundPeerReconnectPolicy unrepresentable(unrepresentable_limits);
    check(!unrepresentable.valid(),
          "reject retry delays that cannot be represented by the steady clock");

    OutboundPeerReconnectLimits saturating_limits;
    saturating_limits.initial_delay = 100ms;
    saturating_limits.max_delay = 100ms;
    saturating_limits.jitter_percent = 0;
    OutboundPeerReconnectPolicy saturating(saturating_limits);
    const auto near_clock_end =
        OutboundPeerReconnectPolicy::TimePoint::max() - 50ms;
    const auto saturated_due = saturating.schedule_retry(first, near_clock_end);
    check(saturated_due &&
          *saturated_due == OutboundPeerReconnectPolicy::TimePoint::max(),
          "retry deadline saturates instead of overflowing near clock maximum");

    check(!policy.schedule_retry(ServerID{}, now), "reject zero ServerID");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Outbound peer reconnect policy tests: PASS\n";
    return failures ? 1 : 0;
}
