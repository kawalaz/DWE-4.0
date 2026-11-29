#pragma once
// Shared test harness: a real Server and real ClientConnections on the deterministic SimulatedNetwork.
// Not part of the library.
#include "dwe/core/Crypto.h"
#include "dwe/network/ClientConnection.h"
#include "dwe/network/EchoWorkload.h"
#include "dwe/network/Server.h"
#include "dwe/network/SimulatedNetwork.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace dwe::testing {

using namespace dwe::core;
using namespace dwe::network;

// A datagram seen by the recording transport.
struct Capture {
    std::string address;
    std::uint16_t port;
    std::vector<std::uint8_t> bytes;
    TimePoint at;
};

// Transport decorator that records everything the wrapped transport receives (an on-path observer's tap).
class RecordingTransport final : public ITransport {
public:
    RecordingTransport(std::unique_ptr<ITransport> inner, std::shared_ptr<std::vector<Capture>> log, std::function<TimePoint()> clock)
        : inner_(std::move(inner)), log_(std::move(log)), clock_(std::move(clock)) {}
    bool open(std::uint16_t p, std::string* e = nullptr) override { return inner_->open(p, e); }
    bool send_to(const std::string& h, std::uint16_t p, const std::vector<std::uint8_t>& b, std::string* e = nullptr) override {
        if (record_sent) log_sent->push_back({h, p, b, clock_()});
        return inner_->send_to(h, p, b, e);
    }
    bool receive(TransportDatagram& d, int t, std::string* e = nullptr) override {
        const bool r = inner_->receive(d, t, e);
        if (r) log_->push_back({d.address, d.port, d.bytes, clock_()});
        return r;
    }
    std::uint16_t local_port() const override { return inner_->local_port(); }
    void close() override { inner_->close(); }
    bool record_sent = false;
    std::shared_ptr<std::vector<Capture>> log_sent = std::make_shared<std::vector<Capture>>();
private:
    std::unique_ptr<ITransport> inner_;
    std::shared_ptr<std::vector<Capture>> log_;
    std::function<TimePoint()> clock_;
};

struct World {
    SimulatedNetwork net;
    std::unique_ptr<Server> server;
    std::vector<std::unique_ptr<SimTransport>> transports;
    std::vector<std::unique_ptr<ClientConnection>> clients;
    std::vector<std::unique_ptr<EchoWorkload>> workloads;
    ClientConfig client_defaults;
    WorkloadConfig workload_defaults;
    bool use_workloads = true;  // false: the test reads client.drain_delivered() itself
    std::shared_ptr<std::vector<Capture>> server_rx = std::make_shared<std::vector<Capture>>();  // when record_server_rx
    RecordingTransport* server_tap = nullptr;
    ServerConfig server_config;  // as used to create the current server

    // `configure` may adjust the ServerConfig (authenticator, limits, ...) before the server is created.
    explicit World(ImpairmentConfig impairment, std::uint64_t seed, bool rate_limits = false, std::size_t max_sessions = 4096,
                   std::function<void(ServerConfig&)> configure = {}, bool record_server_rx = false)
        : net(impairment, seed) {
        ServerConfig cfg;
        cfg.port = 27015;
        cfg.receive_timeout_ms = 0;
        cfg.connection.max_sessions = max_sessions;
        cfg.connection.security.random = deterministic_random(seed * 7919 + 1);  // reproducible secrets and keys
        if (!rate_limits) cfg.connection.rate = RateLimitConfig::unlimited();
        if (configure) configure(cfg);
        std::unique_ptr<ITransport> transport = net.create_transport("10.0.0.1");
        if (record_server_rx) {
            auto tap = std::make_unique<RecordingTransport>(std::move(transport), server_rx, [this] { return net.now(); });
            server_tap = tap.get();
            transport = std::move(tap);
        }
        server_config = cfg;
        server = std::make_unique<Server>(std::move(transport), cfg, [this] { return net.now(); });
        std::string error;
        if (!server->start(&error)) { std::cerr << "FATAL: server start: " << error << '\n'; std::exit(1); }
        client_defaults.host = "10.0.0.1";
        client_defaults.port = 27015;
        client_defaults.connect_timeout = std::chrono::seconds(20);
    }

    // The server process restarts: all sessions are gone and the cookie secret and session keys are new.
    void restart_server(std::uint64_t random_seed) {
        server.reset();  // closes its socket
        server_config.connection.security.random = deterministic_random(random_seed);
        server = std::make_unique<Server>(net.create_transport("10.0.0.1"), server_config, [this] { return net.now(); });
        std::string error;
        if (!server->start(&error)) { std::cerr << "FATAL: server restart: " << error << '\n'; std::exit(1); }
    }

    ClientConnection& add_client(std::vector<std::uint8_t> credentials = {}) {
        const std::size_t i = clients.size();
        transports.push_back(net.create_transport("10.1." + std::to_string(i / 250) + "." + std::to_string(i % 250 + 1)));
        std::string error;
        if (!transports.back()->open(0, &error)) { std::cerr << "FATAL: client open: " << error << '\n'; std::exit(1); }
        ClientConfig cfg = client_defaults;
        cfg.nonce = 0x1000 + i;
        cfg.credentials = std::move(credentials);
        clients.push_back(std::make_unique<ClientConnection>(*transports.back(), cfg, [this] { return net.now(); }));
        workloads.push_back(std::make_unique<EchoWorkload>(*clients.back(), workload_defaults));
        clients.back()->connect();
        return *clients.back();
    }

    void restart_client(std::size_t i, std::uint64_t nonce, std::vector<std::uint8_t> credentials = {}) {  // new process, same address:port
        ClientConfig cfg = client_defaults;
        cfg.nonce = nonce;
        cfg.credentials = std::move(credentials);
        clients[i] = std::make_unique<ClientConnection>(*transports[i], cfg, [this] { return net.now(); });
        workloads[i] = std::make_unique<EchoWorkload>(*clients[i], workload_defaults);
        clients[i]->connect();
    }

    void step(Duration dt = std::chrono::milliseconds(1)) {
        net.advance(dt);
        server->poll();
        for (std::size_t i = 0; i < clients.size(); ++i) {
            clients[i]->update();
            if (use_workloads) workloads[i]->tick(net.now());
        }
    }
    void run_for(Duration d) {
        const TimePoint end = net.now() + d;
        while (net.now() < end) step();
    }
    bool all_connected() const {
        for (const auto& c : clients) if (!c->connected()) return false;
        return true;
    }
    bool all_reliable_complete() const {
        for (const auto& w : workloads) if (!w->reliable_complete()) return false;
        return true;
    }
    std::uint64_t violations() const {
        std::uint64_t v = 0;
        for (const auto& w : workloads) v += w->violations();
        return v;
    }
};

} // namespace dwe::testing
