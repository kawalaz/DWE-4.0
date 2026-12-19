#include "dwe/world/OpenSslMtlsPeerRegistry.h"
#include "dwe/world/ServerControlFrame.h"

#include <iostream>

using namespace dwe::world;

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    OpenSslMtlsPeerRegistry registry(2);
    check(!registry.authenticated_peer(1), "unknown session has no authenticated identity");
    check(!registry.bind_after_handshake(1, nullptr, {}), "null TLS session fails closed");
    check(!registry.bind_after_handshake(0, nullptr, {}), "zero session fails closed");
    SSL_CTX* probe_context = SSL_CTX_new(TLS_method());
    check(probe_context != nullptr, "create probe TLS context");
    if (probe_context) {
        SSL* unfinished = SSL_new(probe_context);
        check(unfinished != nullptr, "create unhandshaken TLS session");
        if (unfinished) {
            check(!registry.bind_after_handshake(7, unfinished, {}),
                  "unhandshaken TLS session cannot establish server identity");
            SSL_free(unfinished);
        }
        SSL_CTX_free(probe_context);
    }
    check(!registry.unbind(1), "unknown session cannot be unbound");

    SSL_CTX* raw = SSL_CTX_new(TLS_server_method());
    check(raw != nullptr, "create OpenSSL server context");
    if (raw) {
        OpenSslMtlsConfig invalid;
        std::string error;
        check(!OpenSslMtlsPeerRegistry::configure_server_context(raw, invalid, &error),
              "reject empty certificate configuration");
        check(!error.empty(), "configuration failure explains the reason");
        SSL_CTX_free(raw);
    }


    ServerControlFrame first{ServerControlFrameKind::Handoff, {1, 2, 3, 4, 5}};
    ServerControlFrame second{ServerControlFrameKind::Heartbeat, {}};
    auto first_wire = ServerControlFrameCodec::encode(first);
    auto second_wire = ServerControlFrameCodec::encode(second);
    check(first_wire.has_value() && second_wire.has_value(), "encode bounded control frames");
    if (first_wire && second_wire) {
        ServerControlFrameDecoder fragmented;
        std::vector<ServerControlFrame> decoded_frames;
        for (const auto byte : *first_wire) {
            check(fragmented.feed(std::span<const std::uint8_t>(&byte, 1), decoded_frames),
                  "accept one-byte TCP stream fragments");
        }
        check(decoded_frames.size() == 1 && decoded_frames[0].kind == first.kind &&
              decoded_frames[0].payload == first.payload,
              "reassemble a frame delivered one byte at a time");

        std::vector<std::uint8_t> coalesced = *first_wire;
        coalesced.insert(coalesced.end(), second_wire->begin(), second_wire->end());
        ServerControlFrameDecoder combined;
        decoded_frames.clear();
        check(combined.feed(coalesced, decoded_frames), "accept coalesced TCP frames");
        check(decoded_frames.size() == 2 && decoded_frames[0].payload == first.payload &&
              decoded_frames[1].kind == second.kind && decoded_frames[1].payload.empty(),
              "decode multiple frames from one stream read");

        ServerControlFrameLimits tiny;
        tiny.max_frame_bytes = 16;
        ServerControlFrameDecoder bounded(tiny);
        auto oversized = *first_wire;
        oversized[8] = 0;
        oversized[9] = 0;
        oversized[10] = 0;
        oversized[11] = 5;
        decoded_frames.clear();
        check(!bounded.feed(oversized, decoded_frames) && bounded.failed(),
              "reject declared payload above cap before allocation");

        ServerControlFrameLimits one_frame;
        one_frame.max_frames_per_feed = 1;
        ServerControlFrameDecoder capped(one_frame);
        decoded_frames.clear();
        check(!capped.feed(coalesced, decoded_frames) && capped.failed(),
              "cap completed frames emitted from one feed");
    }

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "OpenSSL mTLS registry tests: PASS\n";
    return failures ? 1 : 0;
}
