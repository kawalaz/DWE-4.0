#include "dwe/core/ReplayWindow.h"
#include "dwe/core/Sequence.h"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <algorithm>
#include <set>
#include <string>

namespace {
int failures = 0;
void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}
}

int main() {
    using namespace dwe::core;
    using R = SequenceWindow::Result;

    // Serial arithmetic, including across the 32-bit wrap.
    check(seq_before(1, 2) && seq_after(2, 1) && !seq_before(2, 1), "simple ordering");
    check(!seq_before(5, 5) && !seq_after(5, 5), "equal numbers are neither before nor after");
    check(seq_before(0xFFFFFFFFu, 0), "0xFFFFFFFF is before 0 after wrap");
    check(seq_after(1, 0xFFFFFFF0u), "1 is after 0xFFFFFFF0 after wrap");
    check(seq_before(0xFFFFFFF0u, 5) && !seq_before(5, 0xFFFFFFF0u), "ordering is symmetric across wrap");

    // SequenceWindow: duplicates, reordering inside the window, too old.
    SequenceWindow w;
    check(w.check_and_mark(100) == R::Accepted, "first sequence accepted");
    check(w.check_and_mark(100) == R::Duplicate, "immediate duplicate rejected");
    check(w.check_and_mark(101) == R::Accepted, "next sequence accepted");
    check(w.check_and_mark(99) == R::Accepted, "reordered older sequence inside window accepted once");
    check(w.check_and_mark(99) == R::Duplicate, "reordered sequence is a duplicate the second time");
    check(w.check_and_mark(101) == R::Duplicate, "highest sequence is a duplicate on replay");
    check(w.check_and_mark(150) == R::Accepted, "jump forward inside window width accepted");
    check(w.check_and_mark(100) == R::Duplicate, "old accepted sequence still remembered after small jump");
    check(w.check_and_mark(120) == R::Accepted, "never-seen sequence inside window accepted");
    check(w.check_and_mark(86) == R::TooOld, "sequence exactly one width behind the highest is too old");
    check(w.check_and_mark(87) == R::Accepted, "oldest sequence still inside the window accepted");
    check(w.check_and_mark(10) == R::TooOld, "far older sequence rejected");
    check(w.check_and_mark(150 + 1000) == R::Accepted, "large jump forward resets the window");
    check(w.check_and_mark(150) == R::TooOld, "pre-jump sequence is now too old");

    // Wraparound: a window straddling 0xFFFFFFFF -> 0 must behave like any other.
    SequenceWindow wrap;
    check(wrap.check_and_mark(0xFFFFFFFEu) == R::Accepted, "wrap: first");
    check(wrap.check_and_mark(0xFFFFFFFFu) == R::Accepted, "wrap: next");
    check(wrap.check_and_mark(0) == R::Accepted, "wrap: crossing zero is newer");
    check(wrap.check_and_mark(1) == R::Accepted, "wrap: after zero");
    check(wrap.check_and_mark(0xFFFFFFFEu) == R::Duplicate, "wrap: pre-wrap sequence is a duplicate");
    check(wrap.check_and_mark(0xFFFFFFFFu) == R::Duplicate, "wrap: pre-wrap sequence 2 is a duplicate");
    check(wrap.check_and_mark(0) == R::Duplicate, "wrap: zero is a duplicate");
    check(wrap.highest() == 1, "wrap: highest advanced across wrap");

    // Exhaustive property: every sequence in a long run is accepted exactly once even if replayed.
    SequenceWindow run;
    std::set<std::uint32_t> accepted;
    const std::uint32_t start = 0xFFFFFF00u;  // crosses the wrap
    for (std::uint32_t i = 0; i < 1000; ++i) {
        const std::uint32_t s = start + i;
        for (int replay = 0; replay < 3; ++replay) {
            if (run.check_and_mark(s) == R::Accepted) accepted.insert(s);
        }
    }
    check(accepted.size() == 1000, "each of 1000 consecutive sequences accepted exactly once across wrap");

    // NewestSequence.
    NewestSequence n;
    check(n.accept(5), "newest: first accepted");
    check(!n.accept(5), "newest: duplicate dropped");
    check(!n.accept(4), "newest: older dropped");
    check(n.accept(7), "newest: jump forward accepted (6 is skipped, not retransmitted)");
    check(!n.accept(6), "newest: late 6 is stale and dropped");
    NewestSequence nw;
    check(nw.accept(0xFFFFFFFFu) && nw.accept(0) && !nw.accept(0xFFFFFFFFu), "newest: wraps correctly");

    // ---- ReplayWindow (64-bit packet numbers, 1024 wide)
    {
        using RR = ReplayWindow::Result;
        ReplayWindow r;
        const std::uint64_t base = 5000;  // large enough that "base - age" never underflows
        check(r.check_and_mark(base) == RR::Accepted, "replay: first packet accepted");
        check(r.check_and_mark(base) == RR::Replay, "replay: the same number again is a replay");
        check(r.check_and_mark(base + 1) == RR::Accepted && r.check_and_mark(base + 1) == RR::Replay, "replay: next number once");
        const std::uint64_t top = base + 1;
        check(r.check_and_mark(top - 11) == RR::Accepted && r.check_and_mark(top - 11) == RR::Replay, "replay: reordered number accepted exactly once");
        check(r.check_and_mark(top - 1023) == RR::Accepted, "replay: the oldest slot of the window (age 1023) is usable");
        check(r.check_and_mark(top - 1024) == RR::TooOld, "replay: age 1024 is too old");
        check(r.check_and_mark(top - 1023) == RR::Replay, "replay: the oldest slot cannot be used twice");
        check(r.highest() == top, "replay: stale numbers never move the window");
        // moving across word boundaries must keep the history intact
        ReplayWindow rw;
        std::set<std::uint64_t> accepted_numbers;
        for (std::uint64_t k = 5; k < 5 + 5000; ++k) {
            if (rw.check_and_mark(k) == RR::Accepted) accepted_numbers.insert(k);
        }
        check(accepted_numbers.size() == 5000, "replay: 5000 consecutive numbers all accepted once");
        int replays = 0;
        for (std::uint64_t k = 5 + 5000 - 1000; k < 5 + 5000; ++k) replays += rw.check_and_mark(k) == RR::Replay;
        check(replays == 1000, "replay: the last 1000 numbers are all remembered across the word shifts");
        check(rw.check_and_mark(5 + 5000 - 1100) == RR::TooOld, "replay: older than the window");
        // big forward jump clears history; the old ones are now too old, not replays
        check(rw.check_and_mark(5 + 5000 + 100000) == RR::Accepted && rw.check_and_mark(5 + 5000 + 100000 - 5) == RR::Accepted, "replay: forward jump resets the window");
        check(rw.check_and_mark(5 + 5000 - 1) == RR::TooOld, "replay: pre-jump numbers are too old");
        // jump by exactly one word, by a partial word, and by the full width
        for (const std::uint64_t jump : {64ull, 65ull, 63ull, 1023ull, 1024ull, 1ull}) {
            ReplayWindow j;
            j.check_and_mark(5000);
            j.check_and_mark(4990);
            j.check_and_mark(5000 + jump);
            const bool remembered_5000 = j.check_and_mark(5000) == RR::Replay || j.check_and_mark(5000) == RR::TooOld;
            const bool remembered_4990 = jump + 10 < 1024 ? j.check_and_mark(4990) == RR::Replay : j.check_and_mark(4990) == RR::TooOld;
            check(remembered_5000 && remembered_4990, "replay: history survives a forward jump of " + std::to_string(jump));
        }
        // randomized: compare against a trivial reference model
        std::uint64_t seed = 99;
        auto rnd = [&] { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };
        ReplayWindow fast;
        std::set<std::uint64_t> seen;
        std::uint64_t highest = 0;
        bool bad = false;
        for (int i = 0; i < 200000 && !bad; ++i) {
            const std::uint64_t anchor = highest == 0 ? 1000 : highest;
            const std::uint64_t num = anchor + rnd() % 200 - 100 + (rnd() % 50 == 0 ? rnd() % 3000 : 0);
            RR expected;
            if (highest != 0 && num + 1024 <= highest) expected = RR::TooOld;       // older than the window
            else if (seen.count(num)) expected = RR::Replay;
            else expected = RR::Accepted;
            const RR got = fast.check_and_mark(num);
            if (got != expected) bad = true;
            if (got == RR::Accepted) { seen.insert(num); highest = std::max(highest, num); }
        }
        check(!bad, "replay: matches the reference model on 200000 random packet numbers");
    }

    if (failures == 0) std::cout << "All DWE sequence tests passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
