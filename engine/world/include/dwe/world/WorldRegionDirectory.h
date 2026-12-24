#pragma once

#include "dwe/world/WorldReplication.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_map>

namespace dwe::world {

enum class ServerAvailability : std::uint8_t {
    Online,
    Draining,
    Offline
};

enum class RegionRouteStatus : std::uint8_t {
    Active,
    Migrating,
    Unavailable
};

struct RegionRoute {
    RegionID region{};
    ServerID owner{};
    std::uint64_t epoch{0};
    RegionRouteStatus status{RegionRouteStatus::Active};
    ServerID migration_target{};
};

class WorldRegionDirectory {
public:
    bool register_server(ServerID server) {
        if (!server || servers_.contains(server.value)) return false;
        servers_.emplace(server.value, ServerAvailability::Online);
        return true;
    }

    bool set_server_availability(ServerID server, ServerAvailability availability) {
        switch (availability) {
        case ServerAvailability::Online:
        case ServerAvailability::Draining:
        case ServerAvailability::Offline:
            break;
        default:
            return false;
        }
        auto it = servers_.find(server.value);
        if (!server || it == servers_.end()) return false;
        it->second = availability;
        return true;
    }

    std::optional<ServerAvailability> server_availability(ServerID server) const {
        auto it = servers_.find(server.value);
        if (it == servers_.end()) return std::nullopt;
        return it->second;
    }

    bool can_assign_region(RegionID region, ServerID owner, std::uint64_t epoch) const {
        return region && owner && epoch != 0 && !regions_.contains(region.value) &&
               accepts_new_regions(owner);
    }

    // Initial directory assignment mirrors an already-established RegionAuthority lease.
    // The directory never silently chooses an owner or accepts epoch zero.
    bool assign_region(RegionID region, ServerID owner, std::uint64_t epoch) {
        if (!can_assign_region(region, owner, epoch)) return false;
        regions_.emplace(region.value,
                         RegionRoute{region, owner, epoch, RegionRouteStatus::Active, {}});
        return true;
    }

    // Mark routing as migrating before the existing RegionMigrationCoordinator freezes
    // and transfers authority. The old owner remains the only authority until commit.
    bool begin_migration(RegionID region, ServerID expected_owner,
                         ServerID target, std::uint64_t expected_epoch) {
        auto it = regions_.find(region.value);
        if (it == regions_.end() || !expected_owner || !target ||
            expected_owner == target || it->second.owner != expected_owner ||
            it->second.epoch != expected_epoch ||
            it->second.status != RegionRouteStatus::Active ||
            !accepts_new_regions(target)) return false;
        it->second.status = RegionRouteStatus::Migrating;
        it->second.migration_target = target;
        return true;
    }

    bool can_commit_migration(RegionID region, ServerID expected_owner, ServerID target,
                              std::uint64_t expected_epoch, std::uint64_t new_epoch) const {
        auto it = regions_.find(region.value);
        return it != regions_.end() && it->second.owner == expected_owner &&
               it->second.epoch == expected_epoch &&
               it->second.status == RegionRouteStatus::Migrating &&
               it->second.migration_target == target &&
               expected_epoch != std::numeric_limits<std::uint64_t>::max() &&
               new_epoch == expected_epoch + 1 && can_remain_owner(target);
    }

    // Call only after RegionAuthority::transfer succeeds. Requiring the exact next epoch
    // prevents stale or duplicated control-plane updates from changing the route.
    bool commit_migration(RegionID region, ServerID expected_owner, ServerID target,
                          std::uint64_t expected_epoch, std::uint64_t new_epoch) {
        if (!can_commit_migration(region, expected_owner, target, expected_epoch, new_epoch))
            return false;
        auto it = regions_.find(region.value);
        it->second.owner = target;
        it->second.epoch = new_epoch;
        it->second.status = RegionRouteStatus::Active;
        it->second.migration_target = {};
        return true;
    }

    bool abort_migration(RegionID region, ServerID expected_owner,
                         std::uint64_t expected_epoch) {
        auto it = regions_.find(region.value);
        if (it == regions_.end() || it->second.owner != expected_owner ||
            it->second.epoch != expected_epoch ||
            it->second.status != RegionRouteStatus::Migrating) return false;
        it->second.status = RegionRouteStatus::Active;
        it->second.migration_target = {};
        return true;
    }

    // Rebuild this process-local route from an authoritative lease read.
    // Older epochs and same-epoch owner conflicts are rejected; equal matching epochs
    // clear stale migration state, while newer epochs replace the local route.
    bool reconcile_authority(RegionID region, ServerID owner, std::uint64_t epoch) {
        // A lease remains authoritative even when its owner is currently offline.
        // Preserve the owner/epoch and let lookup() expose Unavailable until it recovers.
        if (!region || !owner || epoch == 0 || !servers_.contains(owner.value)) return false;
        auto it = regions_.find(region.value);
        if (it == regions_.end()) {
            regions_.emplace(region.value,
                             RegionRoute{region, owner, epoch, RegionRouteStatus::Active, {}});
            return true;
        }
        if (epoch < it->second.epoch ||
            (epoch == it->second.epoch && owner != it->second.owner)) return false;
        it->second.owner = owner;
        it->second.epoch = epoch;
        it->second.status = RegionRouteStatus::Active;
        it->second.migration_target = {};
        return true;
    }

    std::optional<RegionRoute> lookup(RegionID region) const {
        auto it = regions_.find(region.value);
        if (it == regions_.end()) return std::nullopt;
        auto route = it->second;
        auto server = servers_.find(route.owner.value);
        if (server == servers_.end() || server->second == ServerAvailability::Offline)
            route.status = RegionRouteStatus::Unavailable;
        return route;
    }

    std::size_t server_count() const noexcept { return servers_.size(); }
    std::size_t region_count() const noexcept { return regions_.size(); }

private:
    bool accepts_new_regions(ServerID server) const {
        auto it = servers_.find(server.value);
        return it != servers_.end() && it->second == ServerAvailability::Online;
    }

    bool can_remain_owner(ServerID server) const {
        auto it = servers_.find(server.value);
        return it != servers_.end() && it->second != ServerAvailability::Offline;
    }

    std::unordered_map<std::uint64_t, ServerAvailability> servers_;
    std::unordered_map<std::uint64_t, RegionRoute> regions_;
};

} // namespace dwe::world
