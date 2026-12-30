#pragma once

#include "dwe/network/TcpSocket.h"
#include "dwe/world/OpenSslMtlsPeerRegistry.h"

#include <openssl/ssl.h>
#include <openssl/x509_vfy.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace dwe::world {

enum class MtlsConnectionRole : std::uint8_t { Client, Server };
enum class MtlsIoStatus : std::uint8_t { Complete, WantRead, WantWrite, Closed, Error };

struct MtlsIoResult {
    MtlsIoStatus status{MtlsIoStatus::Error};
    std::size_t bytes{0};
    int ssl_error{0};
    int native_error{0};
    unsigned long openssl_error{0};
    long certificate_verify_result{X509_V_OK};
};

// Owns one already-connected non-blocking TCP socket and its SSL session.
// SSL uses a custom BIO backed by TcpSocket; this avoids SSL_set_fd's int descriptor
// narrowing on 64-bit Windows SOCKET values. The SSL_CTX remains caller-owned.
// All methods must be called serially by the socket's I/O owner thread. Any registry
// passed to bind_authenticated_peer must outlive this connection (or be unbound first).
class OpenSslMtlsConnection {
public:
    OpenSslMtlsConnection(dwe::network::TcpSocket&& socket, SSL_CTX* context,
                          MtlsConnectionRole role, std::string server_name = {});
    ~OpenSslMtlsConnection();

    OpenSslMtlsConnection(const OpenSslMtlsConnection&) = delete;
    OpenSslMtlsConnection& operator=(const OpenSslMtlsConnection&) = delete;
    OpenSslMtlsConnection(OpenSslMtlsConnection&&) = delete;
    OpenSslMtlsConnection& operator=(OpenSslMtlsConnection&&) = delete;

    bool valid() const noexcept { return ssl_ != nullptr; }
    bool handshake_complete() const noexcept;
    MtlsIoResult advance_handshake();
    MtlsIoResult read(std::span<std::uint8_t> destination);
    // On WantRead/WantWrite, retry with the same logical bytes and length.
    // SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER permits a different address, not changed contents.
    MtlsIoResult write(std::span<const std::uint8_t> source);
    MtlsIoResult advance_shutdown();

    bool bind_authenticated_peer(OpenSslMtlsPeerRegistry& registry,
                                 dwe::core::SessionId session,
                                 const MtlsServerIdentityMap& identities,
                                 std::string* error = nullptr);

    SSL* native_ssl() noexcept { return ssl_; } // diagnostics only; do not drive SSL directly.
    void close() noexcept;

private:
    struct BioState;
    static BIO_METHOD* bio_method() noexcept;
    static int bio_create(BIO* bio) noexcept;
    static int bio_destroy(BIO* bio) noexcept;
    static int bio_read(BIO* bio, char* output, int length) noexcept;
    static int bio_write(BIO* bio, const char* input, int length) noexcept;
    static long bio_ctrl(BIO* bio, int command, long number, void* pointer) noexcept;

    MtlsIoResult classify_ssl_result(int result, int success_status);
    dwe::network::TcpSocket socket_;
    SSL* ssl_{nullptr};
    BioState* bio_state_{nullptr};
    bool peer_bound_{false};
    OpenSslMtlsPeerRegistry* registry_{nullptr};
    dwe::core::SessionId bound_session_{0};
};

} // namespace dwe::world
