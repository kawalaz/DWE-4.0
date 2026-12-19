#pragma once

#include "dwe/core/Crypto.h"
#include "dwe/network/Time.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <chrono>

namespace dwe::network {

struct TokenBucketConfig {
    double rate_per_second = 0.0;  // sustained refill rate
    double burst = 0.0;            // bucket capacity; must be >= the largest single cost
    bool enabled = true;           // false: never limits

    static TokenBucketConfig unlimited() { return {0.0, 0.0, false}; }
};

// Classic token bucket. Refill is computed lazily from the elapsed time, so there is no timer.
class TokenBucket {
public:
    TokenBucket() = default;
    TokenBucket(const TokenBucketConfig& config, TimePoint now)
        : config_(config), tokens_(config.burst), last_(now) {}

    // Takes `cost` tokens if available (all or nothing).
    bool try_consume(double cost, TimePoint now) {
        refill(now);
        if (!config_.enabled) return true;
        if (tokens_ < cost) return false;
        tokens_ -= cost;
        return true;
    }
    // A full bucket is indistinguishable from a bucket that was never created.
    bool is_full(TimePoint now) {
        refill(now);
        return tokens_ >= config_.burst;
    }
    double tokens() const { return tokens_; }

private:
    void refill(TimePoint now) {
        if (now <= last_) return;  // never move backwards
        const double elapsed = std::chrono::duration<double>(now - last_).count();
        tokens_ += elapsed * config_.rate_per_second;
        if (tokens_ > config_.burst) tokens_ = config_.burst;
        last_ = now;
    }

    TokenBucketConfig config_{};
    double tokens_{0.0};
    TimePoint last_{};
};

// One token bucket per remote endpoint, with a hard cap on the number of tracked endpoints.
//
// The cap matters: source addresses on UDP are trivially spoofed, so an attacker can present
// millions of distinct "endpoints". Entries whose bucket has refilled completely carry no
// information and are pruned; if the table is still full after pruning, new endpoints are rejected
// (fail closed) while endpoints that are already tracked keep being served.
class EndpointRateLimiter {
public:
    explicit EndpointRateLimiter(TokenBucketConfig config, std::size_t max_endpoints = 65536,
                                 Duration prune_interval = std::chrono::milliseconds(100))
        : config_(config), max_endpoints_(max_endpoints), prune_interval_(prune_interval) {}

    bool allow(const std::string& key, double cost, TimePoint now);
    // Drops entries that have refilled to capacity. Returns how many were removed.
    std::size_t prune(TimePoint now);

    std::size_t tracked() const { return buckets_.size(); }
    std::uint64_t rejected_table_full() const { return rejected_table_full_; }
    const TokenBucketConfig& config() const { return config_; }

private:
    TokenBucketConfig config_;
    std::size_t max_endpoints_;
    Duration prune_interval_;
    std::unordered_map<std::string, TokenBucket> buckets_;
    TimePoint last_prune_{};
    bool pruned_once_{false};
    std::uint64_t rejected_table_full_{0};
};

// Token buckets in a table of FIXED size, indexed by a keyed hash of the key (HMAC-SHA-256 under a random
// secret, so an attacker cannot engineer collisions).
//
// This is what limits traffic from senders that are not yet authenticated. A table keyed by the sender's
// address (EndpointRateLimiter) can be saturated by an attacker who forges many source addresses: it either
// grows without bound or, when capped, starts refusing new senders - which turns the limiter into the attack.
// Here memory is constant and nothing is ever refused for lack of room: unrelated senders only share a bucket
// when they hash to the same slot, so collateral damage is proportional to the attacker's share of the slots.
class HashedRateLimiter {
public:
    HashedRateLimiter(TokenBucketConfig config, std::size_t slots, std::span<const std::uint8_t> hash_key);

    bool allow(std::string_view key, TimePoint now);

    std::size_t slots() const { return slots_.size(); }
    std::size_t slot_of(std::string_view key) const;     // for tests and diagnostics
    std::size_t depleted_slots(TimePoint now) const;     // slots that currently refuse a request; O(slots)
    const TokenBucketConfig& config() const { return config_; }

private:
    struct Slot {
        double tokens;
        std::int64_t last_ns;
    };
    TokenBucketConfig config_;
    dwe::core::HmacSha256 hash_;
    std::vector<Slot> slots_;
};

} // namespace dwe::network
