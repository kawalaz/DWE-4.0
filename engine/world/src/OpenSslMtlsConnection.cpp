#include "dwe/world/OpenSslMtlsConnection.h"

#include <openssl/err.h>

#include <algorithm>
#include <climits>
#include <memory>
#include <utility>

namespace dwe::world {

struct OpenSslMtlsConnection::BioState {
    dwe::network::TcpSocket* socket{nullptr};
    int native_error{0};
    bool eof{false};
    int close_flag{BIO_NOCLOSE};
};

BIO_METHOD* OpenSslMtlsConnection::bio_method() noexcept {
    static BIO_METHOD* method = []() noexcept -> BIO_METHOD* {
        BIO_METHOD* value = BIO_meth_new(BIO_TYPE_SOURCE_SINK | BIO_get_new_index(),
                                          "DWE non-blocking TcpSocket BIO");
        if (!value) return nullptr;
        if (BIO_meth_set_create(value, &OpenSslMtlsConnection::bio_create) != 1 ||
            BIO_meth_set_destroy(value, &OpenSslMtlsConnection::bio_destroy) != 1 ||
            BIO_meth_set_read(value, &OpenSslMtlsConnection::bio_read) != 1 ||
            BIO_meth_set_write(value, &OpenSslMtlsConnection::bio_write) != 1 ||
            BIO_meth_set_ctrl(value, &OpenSslMtlsConnection::bio_ctrl) != 1) {
            BIO_meth_free(value);
            return nullptr;
        }
        return value;
    }();
    return method;
}

int OpenSslMtlsConnection::bio_create(BIO* bio) noexcept {
    if (!bio) return 0;
    BIO_set_init(bio, 1);
    BIO_set_data(bio, nullptr);
    BIO_set_shutdown(bio, BIO_NOCLOSE);
    return 1;
}

int OpenSslMtlsConnection::bio_destroy(BIO* bio) noexcept {
    if (!bio) return 0;
    BIO_set_data(bio, nullptr);
    BIO_set_init(bio, 0);
    return 1;
}

int OpenSslMtlsConnection::bio_read(BIO* bio, char* output, int length) noexcept {
    if (!bio || !output || length <= 0) return 0;
    BIO_clear_retry_flags(bio);
    auto* state = static_cast<BioState*>(BIO_get_data(bio));
    if (!state || !state->socket) return -1;
    state->native_error = 0;
    const auto result = state->socket->receive(std::span<std::uint8_t>(
        reinterpret_cast<std::uint8_t*>(output), static_cast<std::size_t>(length)));
    if (result.status == dwe::network::TcpSocketStatus::Ok)
        return static_cast<int>(result.bytes);
    if (result.status == dwe::network::TcpSocketStatus::WouldBlock ||
        result.status == dwe::network::TcpSocketStatus::InProgress) {
        BIO_set_retry_read(bio);
        return -1;
    }
    if (result.status == dwe::network::TcpSocketStatus::Closed) {
        state->eof = true;
        return 0;
    }
    state->native_error = result.native_error;
    return -1;
}

int OpenSslMtlsConnection::bio_write(BIO* bio, const char* input, int length) noexcept {
    if (!bio || !input || length <= 0) return 0;
    BIO_clear_retry_flags(bio);
    auto* state = static_cast<BioState*>(BIO_get_data(bio));
    if (!state || !state->socket) return -1;
    state->native_error = 0;
    const auto result = state->socket->send(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(input), static_cast<std::size_t>(length)));
    if (result.status == dwe::network::TcpSocketStatus::Ok)
        return static_cast<int>(result.bytes);
    if (result.status == dwe::network::TcpSocketStatus::WouldBlock ||
        result.status == dwe::network::TcpSocketStatus::InProgress) {
        BIO_set_retry_write(bio);
        return -1;
    }
    state->native_error = result.native_error;
    return -1;
}

long OpenSslMtlsConnection::bio_ctrl(BIO* bio, int command, long number, void*) noexcept {
    if (!bio) return 0;
    auto* state = static_cast<BioState*>(BIO_get_data(bio));
    switch (command) {
    case BIO_CTRL_FLUSH: return 1;
    case BIO_CTRL_PENDING:
    case BIO_CTRL_WPENDING: return 0;
    case BIO_CTRL_EOF: return state && state->eof ? 1 : 0;
    case BIO_CTRL_GET_CLOSE: return state ? state->close_flag : BIO_NOCLOSE;
    case BIO_CTRL_SET_CLOSE:
        if (state) state->close_flag = static_cast<int>(number);
        return 1;
    case BIO_CTRL_DUP: return 1;
    default: return 0;
    }
}

OpenSslMtlsConnection::OpenSslMtlsConnection(
    dwe::network::TcpSocket&& socket, SSL_CTX* context, MtlsConnectionRole role,
    std::string server_name)
    : socket_(std::move(socket)) {
    if (!socket_.is_open() || !context) return;
    BIO_METHOD* method = bio_method();
    if (!method) return;

    ssl_ = SSL_new(context);
    if (!ssl_) return;

    auto state = std::make_unique<BioState>();
    state->socket = &socket_;
    BIO* bio = BIO_new(method);
    if (!bio) {
        SSL_free(ssl_);
        ssl_ = nullptr;
        return;
    }
    BIO_set_data(bio, state.get());
    bio_state_ = state.release();
    SSL_set_bio(ssl_, bio, bio);

    SSL_set_mode(ssl_, SSL_MODE_ENABLE_PARTIAL_WRITE |
                       SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    if (role == MtlsConnectionRole::Client) {
        if (!server_name.empty() &&
            SSL_set_tlsext_host_name(ssl_, server_name.c_str()) != 1) {
            close();
            return;
        }
        SSL_set_connect_state(ssl_);
    } else {
        SSL_set_accept_state(ssl_);
    }
}

OpenSslMtlsConnection::~OpenSslMtlsConnection() { close(); }

bool OpenSslMtlsConnection::handshake_complete() const noexcept {
    return ssl_ && SSL_is_init_finished(ssl_) == 1;
}

MtlsIoResult OpenSslMtlsConnection::classify_ssl_result(int result, int success_status) {
    if (result == 1)
        return {static_cast<MtlsIoStatus>(success_status), 0, 0, 0};
    const int error = SSL_get_error(ssl_, result);
    const int native_error = bio_state_ ? bio_state_->native_error : 0;
    const auto openssl_error = ERR_peek_last_error();
    const auto verify_result = ssl_ ? SSL_get_verify_result(ssl_) : X509_V_OK;
    if (error == SSL_ERROR_WANT_READ)
        return {MtlsIoStatus::WantRead, 0, error, native_error, openssl_error, verify_result};
    if (error == SSL_ERROR_WANT_WRITE)
        return {MtlsIoStatus::WantWrite, 0, error, native_error, openssl_error, verify_result};
    if (error == SSL_ERROR_ZERO_RETURN)
        return {MtlsIoStatus::Closed, 0, error, native_error, openssl_error, verify_result};
    return {MtlsIoStatus::Error, 0, error, native_error, openssl_error, verify_result};
}

MtlsIoResult OpenSslMtlsConnection::advance_handshake() {
    if (!ssl_) return {MtlsIoStatus::Error};
    if (handshake_complete()) return {MtlsIoStatus::Complete};
    ERR_clear_error();
    const int result = SSL_do_handshake(ssl_);
    auto status = classify_ssl_result(result, static_cast<int>(MtlsIoStatus::Complete));
    if (status.status == MtlsIoStatus::Closed || status.status == MtlsIoStatus::Error)
        close();
    return status;
}

MtlsIoResult OpenSslMtlsConnection::read(std::span<std::uint8_t> destination) {
    if (!ssl_ || !handshake_complete()) return {MtlsIoStatus::Error};
    if (destination.empty()) return {MtlsIoStatus::Complete};
    std::size_t bytes = 0;
    ERR_clear_error();
    const int result = SSL_read_ex(ssl_, destination.data(), destination.size(), &bytes);
    if (result == 1) return {MtlsIoStatus::Complete, bytes, 0, 0};
    auto status = classify_ssl_result(result, static_cast<int>(MtlsIoStatus::Complete));
    // Preserve SSL state after peer close_notify so the control channel can answer it
    // with our own close_notify via advance_shutdown().
    if (status.status == MtlsIoStatus::Error) close();
    return status;
}

MtlsIoResult OpenSslMtlsConnection::write(std::span<const std::uint8_t> source) {
    if (!ssl_ || !handshake_complete()) return {MtlsIoStatus::Error};
    if (source.empty()) return {MtlsIoStatus::Complete};
    std::size_t bytes = 0;
    ERR_clear_error();
    const int result = SSL_write_ex(ssl_, source.data(), source.size(), &bytes);
    if (result == 1) return {MtlsIoStatus::Complete, bytes, 0, 0};
    auto status = classify_ssl_result(result, static_cast<int>(MtlsIoStatus::Complete));
    // As with read(), preserve SSL state on a peer close_notify so shutdown can be
    // completed even if a pending application write observes it first.
    if (status.status == MtlsIoStatus::Error) close();
    return status;
}

MtlsIoResult OpenSslMtlsConnection::advance_shutdown() {
    if (!ssl_) return {MtlsIoStatus::Closed};
    ERR_clear_error();
    const int result = SSL_shutdown(ssl_);
    if (result == 1) {
        close();
        return {MtlsIoStatus::Closed};
    }
    if (result == 0) return {MtlsIoStatus::WantRead};
    auto status = classify_ssl_result(result, static_cast<int>(MtlsIoStatus::Closed));
    if (status.status == MtlsIoStatus::Error) close();
    return status;
}

bool OpenSslMtlsConnection::bind_authenticated_peer(
    OpenSslMtlsPeerRegistry& registry, dwe::core::SessionId session,
    const MtlsServerIdentityMap& identities, std::string* error) {
    if (!ssl_ || !handshake_complete() || peer_bound_) {
        if (error) *error = "TLS handshake is incomplete or peer identity is already bound";
        return false;
    }
    if (!registry.bind_after_handshake(session, ssl_, identities, error)) return false;
    registry_ = &registry;
    bound_session_ = session;
    peer_bound_ = true;
    return true;
}

void OpenSslMtlsConnection::close() noexcept {
    if (peer_bound_ && registry_) registry_->unbind(bound_session_);
    registry_ = nullptr;
    bound_session_ = 0;
    peer_bound_ = false;
    if (ssl_) {
        SSL_free(ssl_); // Frees the BIO before the socket member is destroyed.
        ssl_ = nullptr;
    }
    if (bio_state_) {
        delete bio_state_;
        bio_state_ = nullptr;
    }
    socket_.close();
}

} // namespace dwe::world
