#include "dwe/network/RateLimiter.h"

#include <algorithm>
#include <chrono>

#include <cstddef>
#include <string>

namespace dwe::network {

bool EndpointRateLimiter::allow(const std::string& key, double cost, TimePoint now) {
    if (!config_.enabled) return true;

    auto it = buckets_.find(key);
    if (it == buckets_.end()) {
        if (buckets_.size() >= max_endpoints_) {
            // Pruning is O(n); doing it for every packet while full would turn the defence into
            // the attack, so it is throttled.
            if (!pruned_once_ || now - last_prune_ >= prune_interval_) prune(now);
            if (buckets_.size() >= max_endpoints_) {
                ++rejected_table_full_;
                return false;
            }
        }
        it = buckets_.emplace(key, TokenBucket(config_, now)).first;
    }
    return it->second.try_consume(cost, now);
}

std::size_t EndpointRateLimiter::prune(TimePoint now) {
    pruned_once_ = true;
    last_prune_ = now;
    std::size_t removed = 0;
    for (auto it = buckets_.begin(); it != buckets_.end();) {
        if (it->second.is_full(now)) {
            it = buckets_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

HashedRateLimiter::HashedRateLimiter(TokenBucketConfig config, std::size_t slots, std::span<const std::uint8_t> hash_key)
    : config_(config), hash_(hash_key), slots_(slots == 0 ? 1 : slots, Slot{config.burst, 0}) {}

std::size_t HashedRateLimiter::slot_of(std::string_view key) const {
    const auto digest = hash_.compute(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(key.data()), key.size()));
    std::uint64_t h = 0;
    for (int i = 0; i < 8; ++i) h = (h << 8) | digest[static_cast<std::size_t>(i)];
    return static_cast<std::size_t>(h % slots_.size());
}

bool HashedRateLimiter::allow(std::string_view key, TimePoint now) {
    if (!config_.enabled) return true;
    Slot& slot = slots_[slot_of(key)];
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    if (now_ns > slot.last_ns) {
        slot.tokens = std::min(config_.burst, slot.tokens + static_cast<double>(now_ns - slot.last_ns) * 1e-9 * config_.rate_per_second);
        slot.last_ns = now_ns;
    }
    if (slot.tokens < 1.0) return false;
    slot.tokens -= 1.0;
    return true;
}

std::size_t HashedRateLimiter::depleted_slots(TimePoint now) const {
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    std::size_t n = 0;
    for (const auto& slot : slots_) {
        double tokens = slot.tokens;
        if (now_ns > slot.last_ns) tokens = std::min(config_.burst, tokens + static_cast<double>(now_ns - slot.last_ns) * 1e-9 * config_.rate_per_second);
        if (tokens < 1.0) ++n;
    }
    return n;
}

} // namespace dwe::network
