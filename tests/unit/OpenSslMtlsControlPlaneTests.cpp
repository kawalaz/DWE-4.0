#include "dwe/world/OpenSslMtlsControlPlane.h"

#include <openssl/ssl.h>

#include <chrono>
#include <iostream>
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
        limits.max_event_bytes_per_poll = 2u * 1024u * 1024u;
        limits.max_global_pending_bytes = 128u * 1024u;
        dwe::world::OpenSslMtlsControlPlaneLimits invalid_shutdown_limits = limits;
        invalid_shutdown_limits.shutdown_timeout = std::chrono::milliseconds(0);
        dwe::world::OpenSslMtlsControlPlane invalid_shutdown_manager(
            context, registry, identities, invalid_shutdown_limits);
        error.clear();
        check(!invalid_shutdown_manager.listen("127.0.0.1", 0, 16, &error) &&
              !error.empty(),
              "reject a zero TLS shutdown deadline");

        auto excessive_shutdown_limits = limits;
        excessive_shutdown_limits.shutdown_timeout = std::chrono::minutes(2);
        dwe::world::OpenSslMtlsControlPlane excessive_shutdown_manager(
            context, registry, identities, excessive_shutdown_limits);
        error.clear();
        check(!excessive_shutdown_manager.listen("127.0.0.1", 0, 16, &error) &&
              !error.empty(),
              "reject a TLS shutdown deadline above the hard upper bound");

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
        check(!manager.retire_peer(999),
              "reject retirement requests for unknown sessions");

        SSL_CTX* invalid_replacement = SSL_CTX_new(TLS_server_method());
        check(invalid_replacement != nullptr, "create invalid replacement context");
        error.clear();
        check(!manager.rotate_contexts(invalid_replacement, nullptr, &error) &&
              !error.empty(),
              "reject replacement server context that does not require client certificates");
        SSL_CTX_free(invalid_replacement);

        SSL_CTX* replacement = SSL_CTX_new(TLS_server_method());
        check(replacement != nullptr, "create replacement server context");
        if (replacement) {
            SSL_CTX_set_verify(replacement,
                SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
            error.clear();
            check(manager.rotate_contexts(replacement, nullptr, &error),
                  "accept a valid replacement server context");
            SSL_CTX_free(replacement);
            check(manager.listening(),
                  "context rotation leaves the existing listener running");
        }

        std::vector<dwe::world::ControlPlaneEvent> events;
        const auto poll = manager.poll(events);
        check(poll.accepted == 0 && poll.authenticated == 0 &&
              poll.received_frames == 0 && manager.peer_count() == 0,
              "empty poll does not invent peers or events");
        check(events.empty(), "empty poll leaves the event batch empty");
        check(!manager.queue(1, {dwe::world::ServerControlFrameKind::Status, {1}}),
              "reject queue attempts for unknown sessions");

        dwe::core::SessionId outbound_session = 0;
        error.clear();
        check(!manager.connect_peer("127.0.0.1", 1, dwe::world::ServerID{1},
                                    "localhost", &outbound_session, &error) &&
              outbound_session == 0 && !error.empty(),
              "reject outbound dials when no verified TLS client context is configured");

        SSL_CTX* client_without_identity = SSL_CTX_new(TLS_client_method());
        check(client_without_identity != nullptr,
              "create client TLS context without a local certificate");
        if (client_without_identity) {
            SSL_CTX_set_verify(client_without_identity, SSL_VERIFY_PEER, nullptr);
            dwe::world::OpenSslMtlsControlPlane no_client_identity(
                context, client_without_identity, registry, identities, limits);
            error.clear();
            check(!no_client_identity.connect_peer(
                      "127.0.0.1", 1, dwe::world::ServerID{1},
                      "localhost", &outbound_session, &error) &&
                  outbound_session == 0 && !error.empty(),
                  "reject outbound dials without a configured client certificate and key");
            SSL_CTX_free(client_without_identity);
        }


        manager.close();
        check(!manager.listening() && manager.peer_count() == 0,
              "close listener and release peer state");
        SSL_CTX_free(context);
    }

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "OpenSSL mTLS control-plane tests: PASS\n";
    return failures ? 1 : 0;
}
