#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <unordered_map>

namespace dwe::world {

// Single-threaded telemetry for the sustained replication path. Call from the same
// serialized world/network tick that owns the replication coordinator and outbox.
class ReplicationLoadMetrics {
public:
    using Clock = std::chrono::steady_clock;

    struct Config {
        std::size_t slow_queue_bytes{1u << 20};
        std::size_t slow_queue_batches{64};
        double slow_ack_latency_ms{250.0};
        std::uint32_t slow_consecutive_timeouts{3};
        double ewma_alpha{0.2};
    };

    struct ClientSnapshot {
        std::size_t queued_batches{0};
        std::size_t queued_bytes{0};
        std::size_t outstanding_batches{0};
        std::uint64_t batches_enqueued{0};
        std::uint64_t batches_sent{0};
        std::uint64_t batches_acknowledged{0};
        std::uint64_t retries{0};
        std::uint64_t ack_timeouts{0};
        std::uint32_t consecutive_ack_timeouts{0};
        double last_ack_latency_ms{0.0};
        double ewma_ack_latency_ms{0.0};
        double max_ack_latency_ms{0.0};
    };

    ReplicationLoadMetrics() = default;\n\n    explicit ReplicationLoadMetrics(Config config) : config_(config) {
        config_.ewma_alpha = std::clamp(config_.ewma_alpha, 0.0, 1.0);
    }

    bool add_client(std::uint64_t client) {
        if (client == 0) return false;
        return clients_.try_emplace(client).second;
    }

    bool remove_client(std::uint64_t client) {
        return clients_.erase(client) != 0;
    }

    bool record_enqueued(std::uint64_t client, std::size_t bytes) {
        auto* state = find(client);
        if (!state || bytes > static_cast<std::size_t>(-1) - state->metrics.queued_bytes)
            return false;
        ++state->metrics.queued_batches;
        ++state->metrics.batches_enqueued;
        state->metrics.queued_bytes += bytes;
        return true;
    }

    bool record_dequeued(std::uint64_t client, std::size_t bytes) {
        auto* state = find(client);
        if (!state || state->metrics.queued_batches == 0 ||
            bytes > state->metrics.queued_bytes) return false;
        --state->metrics.queued_batches;
        state->metrics.queued_bytes -= bytes;
        return true;
    }

    bool record_sent(std::uint64_t client, Clock::time_point now = Clock::now()) {
        auto* state = find(client);
        if (!state) return false;
        state->sent_at.push_back(now);
        ++state->metrics.batches_sent;
        return true;
    }

    std::optional<double> record_acknowledged(
        std::uint64_t client, Clock::time_point now = Clock::now()) {
        auto* state = find(client);
        if (!state || state->sent_at.empty()) return std::nullopt;
        const double latency = std::max(0.0,
            std::chrono::duration<double, std::milli>(now - state->sent_at.front()).count());
        state->sent_at.pop_front();
        auto& metrics = state->metrics;
        ++metrics.batches_acknowledged;
        metrics.consecutive_ack_timeouts = 0;
        metrics.last_ack_latency_ms = latency;
        metrics.max_ack_latency_ms = std::max(metrics.max_ack_latency_ms, latency);
        metrics.ewma_ack_latency_ms = metrics.batches_acknowledged == 1
            ? latency
            : config_.ewma_alpha * latency +
              (1.0 - config_.ewma_alpha) * metrics.ewma_ack_latency_ms;
        return latency;
    }

    bool record_retry(std::uint64_t client) {
        auto* state = find(client);
        if (!state) return false;
        ++state->metrics.retries;
        return true;
    }

    bool record_ack_timeout(std::uint64_t client) {
        auto* state = find(client);
        if (!state) return false;
        ++state->metrics.ack_timeouts;
        ++state->metrics.consecutive_ack_timeouts;
        if (!state->sent_at.empty()) state->sent_at.pop_front();
        return true;
    }

    std::optional<ClientSnapshot> snapshot(std::uint64_t client) const {
        const auto it = clients_.find(client);
        if (it == clients_.end()) return std::nullopt;
        auto result = it->second.metrics;
        result.outstanding_batches = it->second.sent_at.size();
        return result;
    }

    bool is_slow(std::uint64_t client) const {
        const auto value = snapshot(client);
        if (!value) return false;
        return value->queued_bytes >= config_.slow_queue_bytes ||
               value->queued_batches >= config_.slow_queue_batches ||
               value->ewma_ack_latency_ms >= config_.slow_ack_latency_ms ||
               value->consecutive_ack_timeouts >= config_.slow_consecutive_timeouts;
    }

    std::size_t client_count() const noexcept { return clients_.size(); }

private:
    struct ClientState {
        ClientSnapshot metrics;
        std::deque<Clock::time_point> sent_at;
    };

    ClientState* find(std::uint64_t client) {
        const auto it = clients_.find(client);
        return it == clients_.end() ? nullptr : &it->second;
    }

    Config config_;
    std::unordered_map<std::uint64_t, ClientState> clients_;
};

} // namespace dwe::world
