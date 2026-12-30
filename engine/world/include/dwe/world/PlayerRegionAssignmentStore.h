#pragma once

#include "dwe/network/Authenticator.h"
#include "dwe/world/WorldReplication.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace dwe::world {

// Stable authenticated player identity -> region subscription. Unlike ClientID and
// SessionId, PlayerId survives a transport reconnect. The persistent backend stores
// only the player's desired region; current owner/epoch must always be resolved from
// IRegionAuthorityStore when a session reconnects.
struct PlayerRegionAssignment {
    dwe::network::PlayerId player{0};
    RegionID region{};
};

struct PlayerRegionAssignmentPage {
    std::vector<dwe::network::PlayerId> players;
    dwe::network::PlayerId next_after{0};
    bool has_more{false};
};

inline constexpr std::size_t kMaxPlayerRegionAssignmentPageSize = 4096;

// Durable implementations must make assign() idempotent for the same pair and
// reject conflicting assignments. move() must atomically compare the expected old
// region and replace it; unassign() must compare the expected region. The reverse
// region index and player index must change in the same transaction. list_players_after()
// is ascending PlayerId keyset pagination, bounded by the supplied limit.
//
// This store deliberately does not store server ownership or epochs. Reconnect code
// must resolve the current lease separately and must never trust a cached owner/epoch.
class IPlayerRegionAssignmentStore {
public:
    virtual ~IPlayerRegionAssignmentStore() = default;
    virtual bool assign(dwe::network::PlayerId player, RegionID region) = 0;
    virtual bool move(dwe::network::PlayerId player, RegionID expected_region,
                      RegionID next_region) = 0;
    virtual bool unassign(dwe::network::PlayerId player, RegionID expected_region) = 0;
    virtual bool region_for(dwe::network::PlayerId player, RegionID& region) const = 0;
    virtual PlayerRegionAssignmentPage list_players_after(
        RegionID region, dwe::network::PlayerId after_player, std::size_t limit) const = 0;
};

// Process-local reference implementation for tests and single-process hosts. It is
// bounded and deterministic, but is NOT durable or shared between server processes.
class InMemoryPlayerRegionAssignmentStore final : public IPlayerRegionAssignmentStore {
public:
    struct Limits {
        std::size_t max_players{1'000'000};
        std::size_t max_players_per_region{100'000};
        std::size_t max_page_size{1024};
    };

    InMemoryPlayerRegionAssignmentStore() : InMemoryPlayerRegionAssignmentStore(Limits{}) {}

    explicit InMemoryPlayerRegionAssignmentStore(Limits limits) : limits_(limits) {
        if (limits_.max_players == 0 || limits_.max_players_per_region == 0 ||
            limits_.max_page_size == 0 ||
            limits_.max_page_size > kMaxPlayerRegionAssignmentPageSize)
            throw std::invalid_argument("invalid player-region assignment limits");
    }

    bool assign(dwe::network::PlayerId player, RegionID region) override {
        if (player == 0 || !region) return false;
        const auto existing = player_regions_.find(player);
        if (existing != player_regions_.end()) return existing->second == region;
        if (player_regions_.size() >= limits_.max_players) return false;
        auto region_it = region_players_.find(region.value);
        if (region_it != region_players_.end() &&
            region_it->second.size() >= limits_.max_players_per_region) return false;
        player_regions_.emplace(player, region);
        region_players_[region.value].insert(player);
        return true;
    }

    bool move(dwe::network::PlayerId player, RegionID expected_region,
              RegionID next_region) override {
        if (player == 0 || !expected_region || !next_region ||
            expected_region == next_region) return false;
        const auto existing = player_regions_.find(player);
        if (existing == player_regions_.end() || existing->second != expected_region)
            return false;
        auto next_it = region_players_.find(next_region.value);
        if (next_it != region_players_.end() &&
            next_it->second.size() >= limits_.max_players_per_region) return false;
        auto old_it = region_players_.find(expected_region.value);
        if (old_it == region_players_.end() || !old_it->second.contains(player))
            return false;

        // Both indexes are updated on the same serialized owner thread.
        old_it->second.erase(player);
        if (old_it->second.empty()) region_players_.erase(old_it);
        region_players_[next_region.value].insert(player);
        existing->second = next_region;
        return true;
    }

    bool unassign(dwe::network::PlayerId player, RegionID expected_region) override {
        const auto existing = player_regions_.find(player);
        if (player == 0 || !expected_region || existing == player_regions_.end() ||
            existing->second != expected_region) return false;
        auto region_it = region_players_.find(expected_region.value);
        if (region_it == region_players_.end() || !region_it->second.contains(player))
            return false;
        region_it->second.erase(player);
        if (region_it->second.empty()) region_players_.erase(region_it);
        player_regions_.erase(existing);
        return true;
    }

    bool region_for(dwe::network::PlayerId player, RegionID& region) const override {
        const auto it = player_regions_.find(player);
        if (it == player_regions_.end()) return false;
        region = it->second;
        return true;
    }

    PlayerRegionAssignmentPage list_players_after(
        RegionID region, dwe::network::PlayerId after_player,
        std::size_t limit) const override {
        if (!region || limit == 0 || limit > limits_.max_page_size)
            throw std::invalid_argument("invalid player-region assignment page size");
        PlayerRegionAssignmentPage page;
        const auto it = region_players_.find(region.value);
        if (it == region_players_.end()) return page;
        auto player = it->second.upper_bound(after_player);
        for (; player != it->second.end() && page.players.size() < limit; ++player)
            page.players.push_back(*player);
        if (player != it->second.end()) {
            page.has_more = true;
            page.next_after = page.players.back();
        } else if (!page.players.empty()) {
            page.next_after = page.players.back();
        }
        return page;
    }

    std::size_t player_count() const noexcept { return player_regions_.size(); }
    std::size_t region_count() const noexcept { return region_players_.size(); }
    std::size_t player_count(RegionID region) const noexcept {
        const auto it = region_players_.find(region.value);
        return it == region_players_.end() ? 0 : it->second.size();
    }

private:
    Limits limits_;
    std::unordered_map<dwe::network::PlayerId, RegionID> player_regions_;
    std::map<std::uint64_t, std::set<dwe::network::PlayerId>> region_players_;
};

} // namespace dwe::world
