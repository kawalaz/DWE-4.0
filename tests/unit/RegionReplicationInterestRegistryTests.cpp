#include "dwe/world/RegionReplicationInterestRegistry.h"

#include <iostream>
#include <vector>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\\n'; ++failures; }
    };

    RegionReplicationInterestRegistry registry({4, 3});
    check(registry.bind({1}, {10}), "bind first client");
    check(registry.bind({2}, {10}), "bind second client");
    check(registry.bind({3}, {20}), "bind client in another region");
    check(registry.bind({1}, {10}), "same client-region bind is idempotent");
    check(!registry.bind({1}, {20}), "client cannot silently move active region scope");
    check(!registry.bind({4}, {10}) || registry.client_count({10}) == 3,
          "region capacity permits only configured number of clients");
    check(registry.client_count() == 3 && registry.region_count() == 2,
          "registry counts unique clients and regions");

    RegionID assigned{};
    check(registry.region_for({2}, assigned) && assigned == RegionID{10},
          "reverse client lookup returns its region");
    const auto clients = registry.clients_for({10});
    check(clients.size() == 2 && clients[0] == ClientID{1} && clients[1] == ClientID{2},
          "region lookup returns deterministic client order");

    std::vector<ClientID> attempted;
    check(!registry.rebind_region({10}, {7}, 2,
        [&](ClientID client, RegionID region, ServerID owner, std::uint64_t epoch) {
            attempted.push_back(client);
            return region == RegionID{10} && owner == ServerID{7} &&
                   epoch == 2 && client != ClientID{2};
        }), "partial client binding is reported");
    check(attempted.size() == 2 && attempted[0] == ClientID{1} &&
              attempted[1] == ClientID{2},
          "all interested clients are attempted despite one failure");

    attempted.clear();
    check(registry.rebind_region({10}, {7}, 2,
        [&](ClientID client, RegionID, ServerID, std::uint64_t) {
            attempted.push_back(client);
            return true;
        }), "retry succeeds when all bindings succeed");
    check(attempted.size() == 2, "retry covers complete interested-client snapshot");
    check(!registry.rebind_region({10}, {7}, 0,
        [](ClientID, RegionID, ServerID, std::uint64_t) { return true; }),
          "reject zero ownership epoch");

    check(registry.unbind({1}), "unbind first client");
    check(!registry.unbind({1}), "duplicate unbind is rejected");
    check(registry.bind({1}, {20}), "explicit unbind permits region reassignment");
    check(registry.client_count({10}) == 1 && registry.client_count({20}) == 2,
          "reverse index remains consistent after reassignment");
    check(registry.unbind({2}) && registry.unbind({1}) && registry.unbind({3}),
          "unbind all clients");
    check(registry.client_count() == 0 && registry.region_count() == 0,
          "empty regions are removed from the registry");

    RegionReplicationInterestRegistry bounded({1, 1});
    check(bounded.bind({1}, {1}), "bounded registry accepts first client");
    check(!bounded.bind({2}, {1}), "global client limit is enforced");
    check(!bounded.bind({1}, {2}), "one active region per client is enforced");

    if (failures) std::cerr << failures << " failure(s)\\n";
    else std::cout << "Region replication interest registry tests: PASS\\n";
    return failures ? 1 : 0;
}
