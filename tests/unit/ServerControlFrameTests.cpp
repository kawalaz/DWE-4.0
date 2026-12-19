#include "dwe/world/ServerControlFrame.h"

#include <cstdint>
#include <iostream>
#include <vector>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    const ServerControlFrame first{ServerControlFrameKind::Handoff, {1, 2, 3}};
    const ServerControlFrame second{ServerControlFrameKind::Heartbeat, {4, 5}};
    const auto first_wire = ServerControlFrameCodec::encode(first);
    const auto second_wire = ServerControlFrameCodec::encode(second);
    check(first_wire.has_value() && second_wire.has_value(), "encode test frames");

    if (first_wire && second_wire) {
        ServerControlFrameLimits limits;
        limits.max_frames_per_feed = 1;

        ServerControlFrameDecoder decoder(limits);
        std::vector<ServerControlFrame> completed;
        check(decoder.feed(*first_wire, completed), "accept first frame in first feed");
        check(decoder.feed(*second_wire, completed),
              "count only frames produced by the current feed, not prior output entries");
        check(completed.size() == 2 && completed[0].kind == first.kind &&
              completed[0].payload == first.payload && completed[1].kind == second.kind,
              "preserve accumulated output while accepting one frame per feed");

        ServerControlFrameDecoder capped(limits);
        std::vector<std::uint8_t> coalesced = *first_wire;
        coalesced.insert(coalesced.end(), second_wire->begin(), second_wire->end());
        std::vector<ServerControlFrame> same_feed;
        check(!capped.feed(coalesced, same_feed) && capped.failed(),
              "reject more than the configured frame count in a single feed");

        ServerControlFrameDecoder per_call_budget;
        std::vector<ServerControlFrame> limited_feed;
        check(!per_call_budget.feed(coalesced, limited_feed, 1) &&
              per_call_budget.failed(),
              "allow the caller to lower the frame budget for an individual feed");

        ServerControlFrameDecoder incremental;
        std::vector<ServerControlFrame> first_batch;
        std::size_t consumed = 0;
        check(incremental.feed_some(coalesced, first_batch, 1, consumed) &&
              consumed == first_wire->size() && first_batch.size() == 1,
              "stop at the frame budget and report the consumed input prefix");
        std::vector<ServerControlFrame> second_batch;
        std::size_t second_consumed = 0;
        check(incremental.feed_some(
                  std::span<const std::uint8_t>(coalesced).subspan(consumed),
                  second_batch, 1, second_consumed) &&
              second_consumed == second_wire->size() && second_batch.size() == 1,
              "resume decoding the retained input suffix on a later poll");
    }

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Server control frame tests: PASS\n";
    return failures ? 1 : 0;
}
