#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace dwe::network {

enum class TcpSocketStatus : std::uint8_t {
    Ok,
    WouldBlock,
    InProgress,
    Closed,
    Error
};

struct TcpIoResult {
    TcpSocketStatus status{TcpSocketStatus::Error};
    std::size_t bytes{0};
    int native_error{0};
};

// Non-blocking TCP socket primitive for the inter-server control plane.
// This is deliberately separate from ITransport: TCP is a byte stream, not a datagram path.
// Each socket is owned by one I/O thread at a time. Do not call send/receive/close concurrently.
class TcpSocket {
public:
    TcpSocket();
    ~TcpSocket();

    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;
    TcpSocket(TcpSocket&& other) noexcept;
    TcpSocket& operator=(TcpSocket&& other) noexcept;

    // Binds and listens. An empty address binds all local interfaces.
    // The socket is non-blocking; port 0 requests an ephemeral port.
    bool listen(const std::string& address, std::uint16_t port, int backlog = 128,
                std::string* error = nullptr);

    // Accepts at most one connection. WouldBlock means there are currently no pending peers.
    TcpSocketStatus accept(TcpSocket& peer, std::string* peer_address = nullptr,
                           std::uint16_t* peer_port = nullptr, int* native_error = nullptr);

    // Starts a non-blocking connection. DNS resolution is synchronous and should be done
    // during control-plane setup, not on the world/simulation thread.
    TcpSocketStatus connect(const std::string& host, std::uint16_t port,
                            int* native_error = nullptr);

    // Completes a connection started by connect(). Call after writability notification.
    // A terminal failure closes the socket; a successful result clears connecting state.
    TcpSocketStatus finish_connect(int* native_error = nullptr);

    // One non-blocking stream operation. Returns InProgress until connect() completes.
    // A successful call may transfer fewer bytes than requested; callers must retain
    // offsets and retry after readiness notifications.
    TcpIoResult send(std::span<const std::uint8_t> bytes);
    TcpIoResult receive(std::span<std::uint8_t> bytes);

    std::uint16_t local_port() const noexcept;
    bool is_open() const noexcept;
    void close() noexcept;

private:
#ifdef _WIN32
    std::uintptr_t socket_{static_cast<std::uintptr_t>(~0ULL)};
    bool runtime_initialized_{false};
#else
    int socket_{-1};
#endif
    bool connecting_{false};
};

} // namespace dwe::network
