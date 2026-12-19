#include "dwe/network/TcpSocket.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {
int failures = 0;
void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}
}

int main() {
    using namespace std::chrono_literals;
    using dwe::network::TcpSocket;
    using dwe::network::TcpSocketStatus;

    // A refused connection must become terminal and release its socket. The same
    // TcpSocket object must then be reusable for a later successful connection.
    TcpSocket failed_client;
    TcpSocket closed_listener;
    std::string error;
    check(closed_listener.listen("127.0.0.1", 0, 4, &error),
          "prepare ephemeral port for refused-connect test");
    const auto refused_port = closed_listener.local_port();
    check(refused_port != 0, "refused-connect test has a valid ephemeral port");
    closed_listener.close();

    int refused_native_error = 0;
    auto refused_status = failed_failed_client.connect("127.0.0.1", refused_port, &refused_native_error);
    if (refused_status == TcpSocketStatus::InProgress) {
        for (int i = 0; i < 2000 && refused_status == TcpSocketStatus::InProgress; ++i) {
            std::this_thread::sleep_for(1ms);
            refused_status = failed_failed_client.finish_connect(&refused_native_error);
        }
    }
    check(refused_status == TcpSocketStatus::Error,
          "connection refusal is reported as a terminal error");
    check(!failed_failed_client.is_open(),
          "failed asynchronous connect closes its socket");

    TcpSocket listener;
    check(listener.listen("127.0.0.1", 0, 16, &error), "listen on loopback ephemeral port");
    const auto port = listener.local_port();
    check(port != 0, "listener reports assigned port");

    // Reuse the same wrapper after the refused connection was cleaned up.
    int native_error = 0;
    auto connect_status = failed_failed_client.connect("127.0.0.1", port, &native_error);
    check(connect_status == TcpSocketStatus::Ok ||
          connect_status == TcpSocketStatus::InProgress, "non-blocking connect starts");

    if (connect_status == TcpSocketStatus::InProgress) {
        bool connected = false;
        for (int i = 0; i < 2000; ++i) {
            connect_status = failed_client.finish_connect(&native_error);
            if (connect_status == TcpSocketStatus::Ok) { connected = true; break; }
            if (connect_status != TcpSocketStatus::InProgress) break;
            std::this_thread::sleep_for(1ms);
        }
        check(connected, "non-blocking connect completes");
    }

    TcpSocket accepted;
    std::string peer_address;
    std::uint16_t peer_port = 0;
    auto accept_status = TcpSocketStatus::WouldBlock;
    for (int i = 0; i < 2000; ++i) {
        accept_status = listener.accept(accepted, &peer_address, &peer_port, &native_error);
        if (accept_status == TcpSocketStatus::Ok) break;
        if (accept_status != TcpSocketStatus::WouldBlock) break;
        std::this_thread::sleep_for(1ms);
    }
    check(accept_status == TcpSocketStatus::Ok, "listener accepts incoming connection");
    check(peer_address == "127.0.0.1", "accepted peer address is numeric loopback");
    check(peer_port != 0, "accepted peer port is reported");

    const std::array<std::uint8_t, 6> payload{0x44, 0x57, 0x45, 0x2d, 0x54, 0x43};
    std::size_t sent_bytes = 0;
    for (int i = 0; i < 2000 && sent_bytes < payload.size(); ++i) {
        const auto result = failed_client.send(std::span<const std::uint8_t>(
            payload.data() + sent_bytes, payload.size() - sent_bytes));
        if (result.status == TcpSocketStatus::Ok) sent_bytes += result.bytes;
        else if (result.status != TcpSocketStatus::WouldBlock) break;
        if (sent_bytes < payload.size()) std::this_thread::sleep_for(1ms);
    }
    check(sent_bytes == payload.size(), "client sends complete stream payload");

    std::array<std::uint8_t, 32> received{};
    std::size_t received_bytes = 0;
    for (int i = 0; i < 2000 && received_bytes < payload.size(); ++i) {
        const auto result = accepted.receive(std::span<std::uint8_t>(
            received.data() + received_bytes, received.size() - received_bytes));
        if (result.status == TcpSocketStatus::Ok) received_bytes += result.bytes;
        else if (result.status != TcpSocketStatus::WouldBlock) break;
        if (received_bytes < payload.size()) std::this_thread::sleep_for(1ms);
    }
    check(received_bytes == payload.size(), "server receives complete stream payload");
    check(std::equal(payload.begin(), payload.end(), received.begin()),
          "TCP payload bytes remain intact");

    failed_client.close();
    bool saw_eof = false;
    for (int i = 0; i < 2000; ++i) {
        const auto result = accepted.receive(received);
        if (result.status == TcpSocketStatus::Closed) { saw_eof = true; break; }
        if (result.status != TcpSocketStatus::WouldBlock) break;
        std::this_thread::sleep_for(1ms);
    }
    check(saw_eof, "peer close is reported as stream EOF");

    listener.close();
    accepted.close();
    check(!listener.is_open() && !accepted.is_open() && !failed_client.is_open(),
          "close releases all TCP sockets");

    if (failures == 0) std::cout << "All DWE TCP socket tests passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
