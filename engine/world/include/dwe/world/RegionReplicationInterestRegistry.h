#pragma once

#include "dwe/world/WorldReplication.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace dwe::world {

// Bounded, serialized host-side index of the one active region scope assigned to
// each replication client. It deliberately stores identities only; authentication,
// session lifetime and calls to ReplicationSessionCoordinator remain host-owned.
struct RegionReplicationInterestLimits {
    std::size_t max_clients{65536};
    std::size_t max_clients_per_region{8192};
};

class RegionReplicationInterestRegistry {
public:
    using RebindFn = std::function<bool(ClientID, RegionID, ServerID, std::uint64_t)>;

    explicit RegionReplicationInterestRegistry(RegionReplicationInterestLimits limits = {})
        : limits_(limits) {
        if (limits_.max_clients == 0 || limits_.max_clients_per_region == 0)
            throw std::invalid_argument("region replication interest limits must be positive");
    }

    // A client has exactly one active region scope, matching
    // ReplicationSessionCoordinator::set_client_scope(). Rebinding the same
    // pair is idempotent; moving to another region requires an explicit unbind.
    bool bind(ClientID client, RegionID region) {
        if (!client || !region) return false;
        const auto existing = client_regions_.find(client.value);
        if (existing != client_regions_.end())
            return existing->second == region;

        if (client_regions_.size() >= limits_.max_clients) return false;
        auto region_it = region_clients_.find(region.value);
        if (region_it != region_clients_.end() &&
            region_it->second.size() >= limits_.max_clients_per_region) return false;

        client_regions_.emplace(client.value, region);
        region_clients_[region.value].insert(client.value);
        return true;
    }

    bool unbind(ClientID client) {
        const auto existing = client_regions_.find(client.value);
        if (existing == client_regions_.end()) return false;
        const auto region = existing->second;
        auto region_it = region_clients_.find(region.value);
        if (region_it == region_clients_.end() ||
            !region_it->second.contains(client.value)) return false;
        client_regions_.erase(existing);
        region_it->second.erase(client.value);
        if (region_it->second.empty()) region_clients_.erase(region_it);
        return true;
    }

    bool region_for(ClientID client, RegionID& region) const noexcept {
        const auto it = client_regions_.find(client.value);
        if (it == client_regions_.end()) return false;
        region = it->second;
        return true;
    }

    std::vector<ClientID> clients_for(RegionID region) const {
        std::vector<ClientID> clients;
        const auto it = region_clients_.find(region.value);
        if (it == region_clients_.end()) return clients;
        for (const auto client : it->second) clients.push_back(ClientID{client});
        return clients;
    }

    // Takes a stable, sorted snapshot before invoking host code. Every client is
    // attempted even if another binding fails; callers can retry the operation
    // because set_client_scope() is idempotent for an identical region/epoch.
    bool rebind_region(RegionID region, ServerID owner, std::uint64_t epoch,
                       const RebindFn& rebind) const {
        if (!region || !owner || epoch == 0 || !rebind) return false;
        const auto clients = clients_for(region);
        bool all_bound = true;
        for (const auto client : clients)
            if (!rebind(client, region, owner, epoch)) all_bound = false;
        return all_bound;
    }

    std::size_t client_count() const noexcept { return client_regions_.size(); }
    std::size_t region_count() const noexcept { return region_clients_.size(); }
    std::size_t client_count(RegionID region) const noexcept {
        const auto it = region_clients_.find(region.value);
        return it == region_clients_.end() ? 0 : it->second.size();
    }

private:
    RegionReplicationInterestLimits limits_;
    std::unordered_map<std::uint64_t, RegionID> client_regions_;
    std::map<std::uint64_t, std::set<std::uint64_t>> region_clients_;
};

} // namespace dwe::world
