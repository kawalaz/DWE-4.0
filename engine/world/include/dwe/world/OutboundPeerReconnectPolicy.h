#pragma once

#include "dwe/world/WorldReplication.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <limits>
#include <unordered_map>

namespace dwe::world {

struct OutboundPeerReconnectLimits {
    std::chrono::milliseconds initial_delay{250};
    std::chrono::milliseconds max_delay{30000};
    std::uint32_t max_attempts{10}; // Zero explicitly opts into unlimited retries.
    std::uint8_t jitter_percent{20}; // Deterministic +/- jitter, capped at 50%.
};

// Deterministic retry scheduler for an owner-thread-managed outbound peer set.
// It does not perform I/O: the service consumes due retries and calls connect_peer().
class OutboundPeerReconnectPolicy {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    explicit OutboundPeerReconnectPolicy(OutboundPeerReconnectLimits limits = {})
        : limits_(limits) {}

    bool valid() const noexcept {
        return limits_.initial_delay.count() > 0 &&
               limits_.max_delay >= limits_.initial_delay &&
               limits_.max_delay.count() > 0 &&
               limits_.max_delay <= std::chrono::duration_cast<std::chrono::milliseconds>(
                   Clock::duration::max()) &&
               limits_.jitter_percent <= 50;
    }

    // Records a failed dial/session and schedules its next retry. A null result
    // means the target is invalid, limits are invalid, or the retry budget is exhausted.
    std::optional<TimePoint> schedule_retry(ServerID server, TimePoint now = Clock::now()) {
        if (!valid() || !server) return std::nullopt;
        auto& state = states_[server.value];
        if (limits_.max_attempts != 0 && state.attempts >= limits_.max_attempts) {
            state.exhausted = true;
            state.scheduled = false;
            return std::nullopt;
        }

        // Unlimited retry mode must not wrap the public uint32_t retry gauge.
        // Once saturated, the capped backoff remains stable for subsequent retries.
        if (state.attempts != std::numeric_limits<std::uint32_t>::max())
            ++state.attempts;
        const auto base = backoff_delay(state.attempts);
        const auto delay = apply_jitter(base, server.value, state.attempts);
        const auto clock_delay = std::chrono::duration_cast<Clock::duration>(delay);
        const auto latest_safe_start = TimePoint::max() - clock_delay;
        state.next_attempt = now > latest_safe_start
            ? TimePoint::max()
            : now + clock_delay;
        state.scheduled = true;
        state.exhausted = false;
        return state.next_attempt;
    }

    bool retry_due(ServerID server, TimePoint now = Clock::now()) const noexcept {
        const auto found = states_.find(server.value);
        return found != states_.end() && found->second.scheduled &&
               now >= found->second.next_attempt;
    }

    // Atomically consumes a due retry so callers cannot dispatch it twice.
    bool take_due_retry(ServerID server, TimePoint now = Clock::now()) noexcept {
        const auto found = states_.find(server.value);
        if (found == states_.end() || !found->second.scheduled ||
            now < found->second.next_attempt) return false;
        found->second.scheduled = false;
        return true;
    }

    std::optional<TimePoint> next_attempt(ServerID server) const noexcept {
        const auto found = states_.find(server.value);
        if (found == states_.end() || !found->second.scheduled) return std::nullopt;
        return found->second.next_attempt;
    }

    std::uint32_t retry_count(ServerID server) const noexcept {
        const auto found = states_.find(server.value);
        return found == states_.end() ? 0 : found->second.attempts;
    }

    bool exhausted(ServerID server) const noexcept {
        const auto found = states_.find(server.value);
        return found != states_.end() && found->second.exhausted;
    }

    // Current gauges; this policy is owner-thread-only, so callers must not
    // read these concurrently with scheduling or state transitions.
    std::size_t scheduled_retry_count() const noexcept {
        std::size_t count = 0;
        for (const auto& [server, state] : states_) {
            (void)server;
            if (state.scheduled) ++count;
        }
        return count;
    }

    std::size_t exhausted_peer_count() const noexcept {
        std::size_t count = 0;
        for (const auto& [server, state] : states_) {
            (void)server;
            if (state.exhausted) ++count;
        }
        return count;
    }

    // Call after successful authentication; a future disconnect starts at initial delay.
    void mark_connected(ServerID server) noexcept { states_.erase(server.value); }
    void forget(ServerID server) noexcept { states_.erase(server.value); }
    void clear() noexcept { states_.clear(); }

private:
    struct State {
        std::uint32_t attempts{0};
        TimePoint next_attempt{};
        bool scheduled{false};
        bool exhausted{false};
    };

    std::chrono::milliseconds backoff_delay(std::uint32_t attempt) const noexcept {
        auto delay = limits_.initial_delay;
        for (std::uint32_t i = 1; i < attempt && delay < limits_.max_delay; ++i) {
            if (delay.count() > limits_.max_delay.count() / 2) return limits_.max_delay;
            delay = std::min(delay * 2, limits_.max_delay);
        }
        return std::min(delay, limits_.max_delay);
    }

    std::chrono::milliseconds apply_jitter(std::chrono::milliseconds base,
                                            std::uint64_t server,
                                            std::uint32_t attempt) const noexcept {
        const auto span = (base.count() / 100) * limits_.jitter_percent +
                          ((base.count() % 100) * limits_.jitter_percent) / 100;
        if (span == 0) return base;
        // Stable mixing spreads peers across the retry window without a shared RNG.
        std::uint64_t value = server ^ (std::uint64_t(attempt) * 0x9E3779B97F4A7C15ULL);
        value ^= value >> 30;
        value *= 0xBF58476D1CE4E5B9ULL;
        value ^= value >> 27;
        value *= 0x94D049BB133111EBULL;
        value ^= value >> 31;
        const auto width = static_cast<std::uint64_t>(span) * 2u + 1u;
        const auto offset = static_cast<std::int64_t>(value % width) - span;
        const auto adjusted = offset > 0 && base.count() >
                limits_.max_delay.count() - offset
            ? limits_.max_delay.count()
            : base.count() + offset;
        return std::chrono::milliseconds(std::max<std::int64_t>(1, adjusted));
    }

    OutboundPeerReconnectLimits limits_;
    std::unordered_map<std::uint64_t, State> states_;
};

} // namespace dwe::world
