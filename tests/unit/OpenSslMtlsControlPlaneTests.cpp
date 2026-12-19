#include "dwe/world/OpenSslMtlsControlPlane.h"

#include <openssl/ssl.h>

#include <chrono>
#include <iostream>
#include <thread>
#include <string>
#include <vector>

int main() {
    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) {
            std::cerr << "FAIL: " << message << '\n';
            ++failures;
        }
    };

    dwe::world::OpenSslMtlsPeerRegistry registry(8);
    const dwe::world::MtlsServerIdentityMap identities{};
    SSL_CTX* context = SSL_CTX_new(TLS_server_method());
    check(context != nullptr, "create TLS server context");

    if (context) {
        dwe::world::OpenSslMtlsControlPlaneLimits invalid_limits;
        invalid_limits.max_peers = 0;
        dwe::world::OpenSslMtlsControlPlane invalid(
            context, registry, identities, invalid_limits);
        std::string error;
        check(!invalid.listen("127.0.0.1", 0, 16, &error),
              "reject a zero peer capacity");
        check(!error.empty(), "explain invalid manager limits");

        dwe::world::OpenSslMtlsControlPlaneLimits limits;
        limits.max_peers = 1;
        limits.max_accepts_per_poll = 2;
        limits.max_events_per_poll = 16;
        limits.max_event_bytes_per_poll = 64u * 1024u;
        limits.max_global_pending_bytes = 128u * 1024u;
        dwe::world::OpenSslMtlsControlPlane unverified_manager(
            context, registry, identities, limits);
        error.clear();
        check(!unverified_manager.listen("127.0.0.1", 0, 16, &error),
              "reject a TLS context that does not require client certificates");

        SSL_CTX_set_verify(context, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
        dwe::world::OpenSslMtlsControlPlane manager(
            context, registry, identities, limits);
        error.clear();
        check(manager.listen("127.0.0.1", 0, 16, &error),
              "start non-blocking control-plane listener on an ephemeral port");
        check(manager.listening() && manager.listening_port() != 0,
              "expose the bound listener port");

        std::vector<dwe::world::ControlPlaneEvent> events;
        const auto poll = manager.poll(events);
        check(poll.accepted == 0 && poll.authenticated == 0 &&
              poll.received_frames == 0 && manager.peer_count() == 0,
              "empty poll does not invent peers or events");
        check(events.empty(), "empty poll leaves the event batch empty");
        check(!manager.queue(1, {dwe::world::ServerControlFrameKind::Status, {1}}),
              "reject queue attempts for unknown sessions");

        const auto connect_client = [&](dwe::network::TcpSocket& socket) {
            int native_error = 0;
            auto status = socket.connect("127.0.0.1", manager.listening_port(), &native_error);
            for (int attempt = 0; status == dwe::network::TcpSocketStatus::InProgress &&
                                  attempt < 2000; ++attempt) {
                status = socket.finish_connect(&native_error);
                if (status == dwe::network::TcpSocketStatus::InProgress)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return status == dwe::network::TcpSocketStatus::Ok;
        };

        dwe::network::TcpSocket first_client;
        check(connect_client(first_client), "connect first TCP peer");
        const auto first_poll = manager.poll(events);
        check(first_poll.accepted == 1 && manager.peer_count() == 1,
              "accept one peer within the configured connection cap");

        dwe::network::TcpSocket second_client;
        check(connect_client(second_client), "connect second TCP peer");
        const auto capped_poll = manager.poll(events);
        check(capped_poll.accepted == 0 && manager.peer_count() == 1,
              "do not accept beyond the configured peer cap");

        first_client.close();
        manager.poll(events);
        check(manager.peer_count() == 0,
              "remove a peer that disconnects during the TLS handshake");
        const auto second_accept = manager.poll(events);
        check(second_accept.accepted == 1 && manager.peer_count() == 1,
              "resume accepting after a peer slot is released");
        second_client.close();
        manager.poll(events);
        check(manager.peer_count() == 0,
              "release the second peer after its TCP disconnect");

        manager.close();
        check(!manager.listening() && manager.peer_count() == 0,
              "close listener and release peer state");
        SSL_CTX_free(context);
    }

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "OpenSSL mTLS control-plane tests: PASS\n";
    return failures ? 1 : 0;
}
