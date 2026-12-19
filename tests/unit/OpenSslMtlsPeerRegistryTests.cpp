#include "dwe/world/OpenSslMtlsPeerRegistry.h"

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

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "OpenSSL mTLS registry tests: PASS\n";
    return failures ? 1 : 0;
}
