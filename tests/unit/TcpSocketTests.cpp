#include "dwe/network/TcpSocket.h"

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

    TcpSocket listener;
    std::string error;
    check(listener.listen("127.0.0.1", 0, 16, &error), "listen on loopback ephemeral port");
    const auto port = listener.local_port();
    check(port != 0, "listener reports assigned port");

    TcpSocket client;
    int native_error = 0;
    auto connect_status = client.connect("127.0.0.1", port, &native_error);
    check(connect_status == TcpSocketStatus::Ok ||
          connect_status == TcpSocketStatus::InProgress, "non-blocking connect starts");

    if (connect_status == TcpSocketStatus::InProgress) {
        bool connected = false;
        for (int i = 0; i < 2000; ++i) {
            connect_status = client.finish_connect(&native_error);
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
    bool sent = false;
    for (int i = 0; i < 2000; ++i) {
        const auto result = client.send(payload);
        if (result.status == TcpSocketStatus::Ok && result.bytes == payload.size()) {
            sent = true;
            break;
        }
        if (result.status != TcpSocketStatus::WouldBlock) break;
        std::this_thread::sleep_for(1ms);
    }
    check(sent, "client sends stream payload");

    std::array<std::uint8_t, 32> received{};
    bool got_payload = false;
    for (int i = 0; i < 2000; ++i) {
        const auto result = accepted.receive(received);
        if (result.status == TcpSocketStatus::Ok) {
            got_payload = result.bytes == payload.size();
            break;
        }
        if (result.status != TcpSocketStatus::WouldBlock) break;
        std::this_thread::sleep_for(1ms);
    }
    check(got_payload, "server receives stream payload");
    check(std::equal(payload.begin(), payload.end(), received.begin()),
          "TCP payload bytes remain intact");

    client.close();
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
    check(!listener.is_open() && !accepted.is_open() && !client.is_open(),
          "close releases all TCP sockets");

    if (failures == 0) std::cout << "All DWE TCP socket tests passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
