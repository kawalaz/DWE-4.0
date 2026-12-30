#include "dwe/world/PlayerRegionAssignmentStore.h"

#include <iostream>
#include <stdexcept>

using namespace dwe::world;
using dwe::network::PlayerId;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    InMemoryPlayerRegionAssignmentStore store({8, 3, 2});
    check(store.assign(1001, {10}), "assign stable player to region");
    check(store.assign(1002, {10}), "assign second player");
    check(store.assign(1003, {10}), "fill region capacity");
    check(store.assign(1001, {10}), "same assignment is idempotent");
    check(!store.assign(1001, {20}), "conflicting assignment is rejected");
    check(!store.assign(1004, {10}), "per-region capacity is enforced");
    check(store.assign(2001, {20}) && store.assign(2002, {20}) &&
              store.assign(2003, {20}), "fill destination region capacity");
    check(store.player_count() == 6 && store.region_count() == 2,
          "player and region counts reflect unique assignments");

    RegionID region{};
    check(store.region_for(1002, region) && region == RegionID{10},
          "stable player lookup returns assigned region");
    check(!store.region_for(9999, region), "unknown player has no assignment");

    const auto first = store.list_players_after({10}, 0, 2);
    check(first.players.size() == 2 && first.players[0] == PlayerId{1001} &&
              first.players[1] == PlayerId{1002} && first.has_more &&
              first.next_after == PlayerId{1002},
          "first page is sorted and exposes a continuation cursor");
    const auto second = store.list_players_after({10}, first.next_after, 2);
    check(second.players.size() == 1 && second.players[0] == PlayerId{1003} &&
              !second.has_more,
          "second page completes keyset enumeration");
    check(store.list_players_after({99}, 0, 2).players.empty(),
          "unknown region returns an empty page");

    check(!store.move(1001, {20}, {30}), "move rejects stale expected region");
    check(!store.move(1001, {10}, {20}), "move rejects a full destination region");
    check(store.unassign(2003, {20}), "unassign frees destination region capacity");
    check(store.unassign(1003, {10}), "unassign frees source region capacity");
    check(!store.unassign(1003, {10}), "duplicate unassign is rejected");
    check(store.move(1001, {10}, {20}), "compare-and-move changes assignment");
    check(store.region_for(1001, region) && region == RegionID{20},
          "player lookup observes moved assignment");
    check(store.player_count({10}) == 1 && store.player_count({20}) == 3,
          "forward and reverse indexes stay consistent after move");
    check(!store.move(1002, {10}, {10}), "same-region move is rejected");

    bool invalid_page_rejected = false;
    try { (void)store.list_players_after({10}, 0, 0); }
    catch (const std::invalid_argument&) { invalid_page_rejected = true; }
    check(invalid_page_rejected, "zero-sized page is rejected");

    check(store.unassign(1001, {20}) && store.unassign(1002, {10}) &&
              store.unassign(2001, {20}) && store.unassign(2002, {20}),
          "remaining assignments can be removed");
    check(store.player_count() == 0 && store.region_count() == 0,
          "empty region indexes are removed");

    InMemoryPlayerRegionAssignmentStore bounded({1, 1, 1});
    check(bounded.assign(7, {1}), "bounded store accepts first player");
    check(!bounded.assign(8, {2}), "global player capacity is enforced");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Player region assignment store tests: PASS\n";
    return failures ? 1 : 0;
}
