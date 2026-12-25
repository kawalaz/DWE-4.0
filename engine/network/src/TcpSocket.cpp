#include "dwe/network/TcpSocket.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cstring>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace dwe::network {
namespace {

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
NativeSocket native(std::uintptr_t value) noexcept { return static_cast<NativeSocket>(value); }
int last_error() noexcept { return WSAGetLastError(); }
bool is_would_block(int value) noexcept { return value == WSAEWOULDBLOCK; }
bool is_connect_pending(int value) noexcept {
    return value == WSAEINPROGRESS || value == WSAEWOULDBLOCK || value == WSAEALREADY;
}
bool is_interrupted(int value) noexcept { return value == WSAEINTR; }
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
NativeSocket native(int value) noexcept { return value; }
int last_error() noexcept { return errno; }
bool is_would_block(int value) noexcept { return value == EAGAIN || value == EWOULDBLOCK; }
bool is_connect_pending(int value) noexcept {
    return value == EINPROGRESS || value == EALREADY || is_would_block(value) || value == EINTR;
}
bool is_interrupted(int value) noexcept { return value == EINTR; }
#endif

void set_error(std::string* out, const char* message) {
    if (out) *out = message;
}

bool set_non_blocking(NativeSocket socket) noexcept {
#ifdef _WIN32
    u_long enabled = 1;
    return ioctlsocket(socket, FIONBIO, &enabled) == 0;
#else
    const int flags = fcntl(socket, F_GETFL, 0);
    return flags >= 0 && fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

void set_tcp_options(NativeSocket socket) noexcept {
    const int enabled = 1;
#ifdef _WIN32
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char*>(&enabled), sizeof(enabled));
#else
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
#endif
}

bool socket_error_is_pending(NativeSocket socket, int& value) noexcept {
#ifdef _WIN32
    int length = sizeof(value);
    return getsockopt(socket, SOL_SOCKET, SO_ERROR,
                      reinterpret_cast<char*>(&value), &length) == 0;
#else
    socklen_t length = sizeof(value);
    return getsockopt(socket, SOL_SOCKET, SO_ERROR, &value, &length) == 0;
#endif
}

} // namespace

TcpSocket::TcpSocket() {
#ifdef _WIN32
    WSADATA data{};
    runtime_initialized_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
#endif
}

TcpSocket::~TcpSocket() { close();
#ifdef _WIN32
    if (runtime_initialized_) WSACleanup();
#endif
}

TcpSocket::TcpSocket(TcpSocket&& other) noexcept {
    socket_ = other.socket_;
    connecting_ = other.connecting_;
#ifdef _WIN32
    runtime_initialized_ = other.runtime_initialized_;
    other.socket_ = static_cast<std::uintptr_t>(~0ULL);
    other.runtime_initialized_ = false;
#else
    other.socket_ = -1;
#endif
    other.connecting_ = false;
}

TcpSocket& TcpSocket::operator=(TcpSocket&& other) noexcept {
    if (this == &other) return *this;
    close();
#ifdef _WIN32
    if (runtime_initialized_) WSACleanup();
    socket_ = other.socket_;
    runtime_initialized_ = other.runtime_initialized_;
    other.socket_ = static_cast<std::uintptr_t>(~0ULL);
    other.runtime_initialized_ = false;
#else
    socket_ = other.socket_;
    other.socket_ = -1;
#endif
    connecting_ = other.connecting_;
    other.connecting_ = false;
    return *this;
}

bool TcpSocket::listen(const std::string& address, std::uint16_t port, int backlog,
                       std::string* error) {
    if (error) error->clear();
    close();
#ifdef _WIN32
    if (!runtime_initialized_) {
        WSADATA data{};
        runtime_initialized_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    if (!runtime_initialized_) {
        set_error(error, "Winsock initialization failed");
        return false;
    }
#endif
    if (backlog < 1) {
        set_error(error, "TCP listen backlog must be positive");
        return false;
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = AI_PASSIVE;
    addrinfo* addresses = nullptr;
    const std::string service = std::to_string(port);
    const char* host = address.empty() ? nullptr : address.c_str();
    if (getaddrinfo(host, service.c_str(), &hints, &addresses) != 0 || !addresses) {
        set_error(error, "could not resolve TCP bind address");
        return false;
    }

    bool bound = false;
    for (auto* item = addresses; item; item = item->ai_next) {
        const auto candidate = ::socket(item->ai_family, item->ai_socktype, item->ai_protocol);
        if (candidate == kInvalidSocket) continue;
        const int reuse = 1;
#ifdef _WIN32
        setsockopt(candidate, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#else
        setsockopt(candidate, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
#endif
        if (!set_non_blocking(candidate) ||
            ::bind(candidate, item->ai_addr,
#ifdef _WIN32
                   static_cast<int>(item->ai_addrlen)
#else
                   static_cast<socklen_t>(item->ai_addrlen)
#endif
                   ) != 0 ||
            ::listen(candidate, backlog) != 0) {
#ifdef _WIN32
            closesocket(candidate);
#else
            ::close(candidate);
#endif
            continue;
        }
        socket_ = static_cast<decltype(socket_)>(candidate);
        connecting_ = false;
        bound = true;
        break;
    }
    freeaddrinfo(addresses);
    if (!bound) {
        set_error(error, "could not create, bind, or listen on TCP socket");
        return false;
    }
    return true;
}

TcpSocketStatus TcpSocket::accept(TcpSocket& peer, std::string* peer_address,
                                  std::uint16_t* peer_port, int* native_error) {
    if (native_error) *native_error = 0;
    if (peer_address) peer_address->clear();
    if (peer_port) *peer_port = 0;
    if (!is_open() || &peer == this) return TcpSocketStatus::Error;

    sockaddr_storage address{};
#ifdef _WIN32
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    NativeSocket accepted = kInvalidSocket;
    do {
        accepted = ::accept(native(socket_),
                            reinterpret_cast<sockaddr*>(&address), &length);
    } while (accepted == kInvalidSocket && is_interrupted(last_error()));
    if (accepted == kInvalidSocket) {
        const int code = last_error();
        if (native_error) *native_error = code;
        return is_would_block(code) ? TcpSocketStatus::WouldBlock : TcpSocketStatus::Error;
    }
    if (!set_non_blocking(accepted)) {
        const int code = last_error();
#ifdef _WIN32
        closesocket(accepted);
#else
        ::close(accepted);
#endif
        if (native_error) *native_error = code;
        return TcpSocketStatus::Error;
    }
    set_tcp_options(accepted);

    peer.close();
#ifdef _WIN32
    if (!peer.runtime_initialized_) {
        WSADATA data{};
        peer.runtime_initialized_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    if (!peer.runtime_initialized_) {
        closesocket(accepted);
        return TcpSocketStatus::Error;
    }
#endif
    peer.socket_ = static_cast<decltype(peer.socket_)>(accepted);
    peer.connecting_ = false;

    if (peer_address || peer_port) {
        char host[NI_MAXHOST]{};
        char service[NI_MAXSERV]{};
        if (getnameinfo(reinterpret_cast<sockaddr*>(&address), length,
                        host, sizeof(host), service, sizeof(service),
                        NI_NUMERICHOST | NI_NUMERICSERV) == 0) {
            if (peer_address) *peer_address = host;
            if (peer_port) {
                try { *peer_port = static_cast<std::uint16_t>(std::stoul(service)); }
                catch (...) { *peer_port = 0; }
            }
        }
    }
    return TcpSocketStatus::Ok;
}

TcpSocketStatus TcpSocket::connect(const std::string& host, std::uint16_t port,
                                  int* native_error) {
    if (native_error) *native_error = 0;
    close();
    if (port == 0 || host.empty()) {
        if (native_error) *native_error = -1;
        return TcpSocketStatus::Error;
    }
#ifdef _WIN32
    if (!runtime_initialized_) {
        WSADATA data{};
        runtime_initialized_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    if (!runtime_initialized_) return TcpSocketStatus::Error;
#endif

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* addresses = nullptr;
    const std::string service = std::to_string(port);
    const int resolve_result = getaddrinfo(host.c_str(), service.c_str(), &hints, &addresses);
    if (resolve_result != 0 || !addresses) {
        if (native_error) *native_error = resolve_result;
        return TcpSocketStatus::Error;
    }

    TcpSocketStatus result = TcpSocketStatus::Error;
    for (auto* item = addresses; item; item = item->ai_next) {
        const auto candidate = ::socket(item->ai_family, item->ai_socktype, item->ai_protocol);
        if (candidate == kInvalidSocket) {
            if (native_error) *native_error = last_error();
            continue;
        }
        if (!set_non_blocking(candidate)) {
            const int code = last_error();
#ifdef _WIN32
            closesocket(candidate);
#else
            ::close(candidate);
#endif
            if (native_error) *native_error = code;
            continue;
        }
        const int rc = ::connect(candidate, item->ai_addr,
#ifdef _WIN32
                                 static_cast<int>(item->ai_addrlen));
#else
                                 static_cast<socklen_t>(item->ai_addrlen));
#endif
        if (rc == 0) {
            socket_ = static_cast<decltype(socket_)>(candidate);
            connecting_ = false;
            set_tcp_options(candidate);
            result = TcpSocketStatus::Ok;
            break;
        }
        const int code = last_error();
        if (is_connect_pending(code)) {
            socket_ = static_cast<decltype(socket_)>(candidate);
            connecting_ = true;
            if (native_error) *native_error = code;
            result = TcpSocketStatus::InProgress;
            break;
        }
#ifdef _WIN32
        closesocket(candidate);
#else
        ::close(candidate);
#endif
        if (native_error) *native_error = code;
    }
    freeaddrinfo(addresses);
    return result;
}

TcpSocketStatus TcpSocket::finish_connect(int* native_error) {
    if (native_error) *native_error = 0;
    if (!is_open() || !connecting_) return TcpSocketStatus::Error;

    // SO_ERROR may still be zero while a non-blocking connect is pending.
    // First wait for the socket to become writable or exceptional; only then
    // is SO_ERROR authoritative for the connection result.
    fd_set write_set;
    fd_set except_set;
    FD_ZERO(&write_set);
    FD_ZERO(&except_set);
    const auto handle = native(socket_);
    FD_SET(handle, &write_set);
    FD_SET(handle, &except_set);
    timeval timeout{};
#ifdef _WIN32
    const int ready = ::select(0, nullptr, &write_set, &except_set, &timeout);
#else
    const int ready = ::select(handle + 1, nullptr, &write_set, &except_set, &timeout);
#endif
    if (ready == 0) return TcpSocketStatus::InProgress;
    if (ready < 0) {
        const int code = last_error();
        if (native_error) *native_error = code;
        if (is_interrupted(code)) return TcpSocketStatus::InProgress;
        close();
        return TcpSocketStatus::Error;
    }

    int code = 0;
    if (!socket_error_is_pending(handle, code)) {
        if (native_error) *native_error = last_error();
        close();
        return TcpSocketStatus::Error;
    }
    if (code == 0) {
        connecting_ = false;
        set_tcp_options(handle);
        return TcpSocketStatus::Ok;
    }
    if (is_connect_pending(code)) {
        if (native_error) *native_error = code;
        return TcpSocketStatus::InProgress;
    }
    if (native_error) *native_error = code;
    close();
    return TcpSocketStatus::Error;
}

TcpIoResult TcpSocket::send(std::span<const std::uint8_t> bytes) {
    if (!is_open()) return {TcpSocketStatus::Error, 0, 0};
    if (connecting_) return {TcpSocketStatus::InProgress, 0, 0};
    if (bytes.empty()) return {TcpSocketStatus::Ok, 0, 0};
#ifdef _WIN32
    const int count = ::send(native(socket_), reinterpret_cast<const char*>(bytes.data()),
                             static_cast<int>(std::min<std::size_t>(bytes.size(), INT_MAX)), 0);
    if (count == SOCKET_ERROR) {
        const int code = last_error();
        return {is_would_block(code) ? TcpSocketStatus::WouldBlock : TcpSocketStatus::Error, 0, code};
    }
#else
    ssize_t count = -1;
    do {
        count = ::send(native(socket_), bytes.data(),
                       std::min<std::size_t>(bytes.size(), static_cast<std::size_t>(SSIZE_MAX)),
                       MSG_NOSIGNAL);
    } while (count < 0 && is_interrupted(last_error()));
    if (count < 0) {
        const int code = last_error();
        return {is_would_block(code) ? TcpSocketStatus::WouldBlock : TcpSocketStatus::Error, 0, code};
    }
#endif
    if (count == 0) return {TcpSocketStatus::Closed, 0, 0};
    return {TcpSocketStatus::Ok, static_cast<std::size_t>(count), 0};
}

TcpIoResult TcpSocket::receive(std::span<std::uint8_t> bytes) {
    if (!is_open()) return {TcpSocketStatus::Error, 0, 0};
    if (connecting_) return {TcpSocketStatus::InProgress, 0, 0};
    if (bytes.empty()) return {TcpSocketStatus::Ok, 0, 0};
#ifdef _WIN32
    const int count = ::recv(native(socket_), reinterpret_cast<char*>(bytes.data()),
                             static_cast<int>(std::min<std::size_t>(bytes.size(), INT_MAX)), 0);
    if (count == SOCKET_ERROR) {
        const int code = last_error();
        return {is_would_block(code) ? TcpSocketStatus::WouldBlock : TcpSocketStatus::Error, 0, code};
    }
#else
    ssize_t count = -1;
    do {
        count = ::recv(native(socket_), bytes.data(),
                       std::min<std::size_t>(bytes.size(), static_cast<std::size_t>(SSIZE_MAX)), 0);
    } while (count < 0 && is_interrupted(last_error()));
    if (count < 0) {
        const int code = last_error();
        return {is_would_block(code) ? TcpSocketStatus::WouldBlock : TcpSocketStatus::Error, 0, code};
    }
#endif
    if (count == 0) return {TcpSocketStatus::Closed, 0, 0};
    return {TcpSocketStatus::Ok, static_cast<std::size_t>(count), 0};
}

std::uint16_t TcpSocket::local_port() const noexcept {
    if (!is_open()) return 0;
    sockaddr_storage address{};
#ifdef _WIN32
    int length = sizeof(address);
#else
    socklen_t length = sizeof(address);
#endif
    if (getsockname(native(socket_), reinterpret_cast<sockaddr*>(&address), &length) != 0)
        return 0;
    if (address.ss_family == AF_INET)
        return ntohs(reinterpret_cast<const sockaddr_in*>(&address)->sin_port);
    if (address.ss_family == AF_INET6)
        return ntohs(reinterpret_cast<const sockaddr_in6*>(&address)->sin6_port);
    return 0;
}

bool TcpSocket::is_open() const noexcept {
#ifdef _WIN32
    return native(socket_) != kInvalidSocket;
#else
    return socket_ >= 0;
#endif
}

void TcpSocket::close() noexcept {
    if (is_open()) {
#ifdef _WIN32
        closesocket(native(socket_));
        socket_ = static_cast<std::uintptr_t>(~0ULL);
#else
        ::close(native(socket_));
        socket_ = -1;
#endif
    }
    connecting_ = false;
}

} // namespace dwe::network
