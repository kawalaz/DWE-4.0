#include "dwe/world/PlayerReconnectControlPlaneV2.h"

#include <algorithm>
#include <iostream>
#include <vector>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    PlayerReconnectControlEnvelopeV2 envelope;
    envelope.message.kind = PlayerReconnectControlKind::Request;
    envelope.message.request_id = 501;
    envelope.message.player = 9001;
    envelope.message.region = {700};
    envelope.message.requester = {12};
    envelope.message.target = {22};
    envelope.message.ownership_epoch = 8;
    envelope.credential.claims = {
        ServerID{44}, "issuer-key", 9001, ServerID{22}, ServerID{12},
        RegionID{700}, 501, 8, 1000, 1020
    };
    envelope.credential.signature.fill(0xa5);

    const auto wire = PlayerReconnectControlCodecV2::encode(envelope);
    check(wire.has_value(), "encode signed DWRC v2 request");
    check(wire && wire->size() == 206, "encode exact bounded v2 envelope size");

    PlayerReconnectControlEnvelopeV2 decoded;
    check(wire && PlayerReconnectControlCodecV2::decode(*wire, decoded),
          "decode signed DWRC v2 request");
    check(decoded.message.request_id == envelope.message.request_id &&
          decoded.message.player == envelope.message.player &&
          decoded.message.requester == envelope.message.requester &&
          decoded.message.target == envelope.message.target &&
          decoded.message.region == envelope.message.region &&
          decoded.message.ownership_epoch == envelope.message.ownership_epoch,
          "round-trip preserves routing and ownership claims");
    check(decoded.credential.claims.issuer == envelope.credential.claims.issuer &&
          decoded.credential.claims.key_id == envelope.credential.claims.key_id &&
          decoded.credential.claims.issued_at_unix == 1000 &&
          decoded.credential.claims.expires_at_unix == 1020 &&
          decoded.credential.signature == envelope.credential.signature,
          "round-trip preserves signed credential material");

    PlayerReconnectControlV2Limits small;
    small.max_frame_bytes = 205;
    check(!PlayerReconnectControlCodecV2::encode(envelope, small),
          "reject frame exceeding configured byte limit");
    small.max_frame_bytes = 512;
    small.credential_policy.max_key_id_bytes = 4;
    check(!PlayerReconnectControlCodecV2::encode(envelope, small),
          "reject key identifier exceeding policy bound");

    if (wire) {
        auto malformed = *wire;
        malformed[4] = 1;
        check(!PlayerReconnectControlCodecV2::decode(malformed, decoded),
              "v2 decoder rejects v1 and unknown protocol versions");

        malformed = *wire;
        malformed[60] = 0;
        check(!PlayerReconnectControlCodecV2::decode(malformed, decoded),
              "reject empty key identifier");

        malformed = *wire;
        malformed.pop_back();
        check(!PlayerReconnectControlCodecV2::decode(malformed, decoded),
              "reject truncated signature");

        malformed = *wire;
        malformed[61] = ' ';
        check(!PlayerReconnectControlCodecV2::decode(malformed, decoded),
              "reject malformed key identifier");

        malformed = *wire;
        malformed[85] ^= 1;
        check(!PlayerReconnectControlCodecV2::decode(malformed, decoded),
              "reject credential whose player claim differs from request");
    }

    auto mismatched = envelope;
    mismatched.credential.claims.requester = {13};
    check(!PlayerReconnectControlCodecV2::encode(mismatched),
          "refuse to encode mismatched requester claim");

    mismatched = envelope;
    mismatched.message.kind = PlayerReconnectControlKind::Accepted;
    check(!PlayerReconnectControlCodecV2::encode(mismatched),
          "v2 credential envelope is request-only");

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "Player reconnect DWRC v2 tests: PASS\n";
    return failures ? 1 : 0;
}
