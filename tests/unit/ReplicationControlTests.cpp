#include "dwe/world/ReplicationControl.h"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <vector>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool value, const char* message) {
        if (!value) {
            std::cerr << "FAIL: " << message << '\n';
            ++failures;
        }
    };

    for (const auto kind : {ReplicationControlKind::Acknowledgement,
                            ReplicationControlKind::ResyncRequest}) {
        const ReplicationControlMessage input{kind, 0x100000002ULL};
        const auto wire = ReplicationControlCodec::encode(input);
        ReplicationControlMessage output;
        check(wire.size() == kReplicationControlWireSize, "control wire has fixed size");
        check(ReplicationControlCodec::decode(wire, output), "valid control message decodes");
        check(output.kind == input.kind && output.sequence == input.sequence,
              "control message round-trips 64-bit sequence");
    }

    ReplicationControlMessage decoded;
    auto malformed = ReplicationControlCodec::encode(
        {ReplicationControlKind::Acknowledgement, 1});
    malformed.pop_back();
    check(!ReplicationControlCodec::decode(malformed, decoded), "truncated control rejected");
    malformed = ReplicationControlCodec::encode(
        {ReplicationControlKind::Acknowledgement, 1});
    malformed[0] ^= 0xff;
    check(!ReplicationControlCodec::decode(malformed, decoded), "wrong magic rejected");
    malformed = ReplicationControlCodec::encode(
        {ReplicationControlKind::Acknowledgement, 1});
    malformed[5] = 99;
    check(!ReplicationControlCodec::decode(malformed, decoded), "unknown control kind rejected");

    ReplicationAckTracker tracker;
    check(!tracker.add_client(0), "zero client id rejected");
    check(tracker.add_client(7), "client registered");
    check(tracker.snapshot_required(7), "new client requires snapshot");
    check(tracker.note_sent(7, 1, true), "snapshot recorded");
    check(!tracker.acknowledge(7, 2), "ack beyond sent sequence rejected");
    check(tracker.acknowledge(7, 1), "snapshot application acknowledged");
    check(!tracker.snapshot_required(7), "snapshot requirement cleared after app ack");
    check(tracker.note_sent(7, 2, false), "delta recorded");
    check(tracker.acknowledge(7, 2), "delta acknowledged");
    check(tracker.last_acknowledged(7) == 2, "last application ack tracked");
    check(!tracker.note_sent(7, 2, false), "duplicate sent sequence rejected");
    check(tracker.request_resync(7, 3), "client can request next-sequence resync");
    check(tracker.snapshot_required(7), "resync request requires fresh snapshot");
    check(tracker.note_sent(7, 3, true), "replacement snapshot recorded");
    check(tracker.acknowledge(7, 3), "replacement snapshot acknowledged");
    check(!tracker.snapshot_required(7), "replacement snapshot clears resync state");
    check(!tracker.request_resync(999, 1), "unknown client cannot request resync");
    check(tracker.remove_client(7), "client removed");
    check(tracker.snapshot_required(7), "removed client is treated as unknown");

    if (failures != 0) {
        std::cerr << failures << " failure(s)\n";
        return EXIT_FAILURE;
    }
    std::cout << "Replication control tests: PASS\n";
    return EXIT_SUCCESS;
}
