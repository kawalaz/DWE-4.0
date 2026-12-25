// Real UDP DWRP load generator. Runs a server and its clients on loopback so the
// benchmark exercises DWEP authentication/reliability, DWRP encoding, chunking and apply.
#include "dwe/network/ClientConnection.h"
#include "dwe/network/Server.h"
#include "dwe/network/UdpTransport.h"
#include "dwe/world/ReplicationClientReceiver.h"
#include "dwe/world/ReplicationServerBridge.h"
#include "dwe/world/ReplicationLoadMetrics.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

using namespace std::chrono_literals;
using namespace dwe::core;
using namespace dwe::network;
using namespace dwe::world;

namespace {
struct Options {
    std::size_t clients{128};
    std::size_t entities{256};
    std::chrono::seconds timeout{30};
    std::size_t ticks{10};
};
struct Client {
    std::unique_ptr<UdpTransport> transport;
    std::unique_ptr<ClientConnection> connection;
    std::unique_ptr<ReplicationClientReceiver> receiver;
    ClientID id{};
    std::uint64_t target_sequence{0};
    std::uint64_t applied_sequence{0};
    std::chrono::steady_clock::time_point sent_at{};
    std::chrono::steady_clock::time_point applied_at{};
    bool phase_done{false};
};
struct PhaseResult {
    bool success{false};
    std::uint64_t payload_bytes{0};
    std::uint64_t chunks{0};
    double elapsed_seconds{0};
    std::vector<double> latency_ms;
};
bool parse_size(const char* value, std::size_t& out) {
    try {
        std::size_t used = 0;
        const auto parsed = std::stoull(value, &used);
        if (value[used] != '\0' || parsed == 0) return false;
        out = static_cast<std::size_t>(parsed);
        return static_cast<unsigned long long>(out) == parsed;
    } catch (...) { return false; }
}
double percentile(std::vector<double> values, double p) {
    if (values.empty()) return 0.0;
    const auto index = std::min(values.size() - 1,
        static_cast<std::size_t>(p * static_cast<double>(values.size() - 1) + 0.5));
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(index), values.end());
    return values[index];
}
void pump(Server& server, std::vector<Client>& clients, ReplicationLoadMetrics* metrics = nullptr) {
    server.poll();
    for (auto& client : clients) {
        client.connection->update();
        if (!client.receiver) continue;
        std::vector<ChannelMessage> messages;
        client.connection->drain_delivered(messages);
        for (const auto& message : messages) {
            const auto status = client.receiver->accept(message, [&](const ReplicationBatch& batch) {
                client.applied_sequence = batch.sequence;
                return true;
            });
            if (status == ReplicationReceiveStatus::Applied && metrics)
                metrics->record_acknowledged(client.id.value);
            if (status == ReplicationReceiveStatus::Applied &&
                client.applied_sequence >= client.target_sequence && client.target_sequence != 0) {
                client.applied_at = std::chrono::steady_clock::now();
                client.phase_done = true;
            }
        }
        client.receiver->expire();
    }
}
PhaseResult run_phase(const char* label, Server& server, std::vector<Client>& clients,
                      ReplicationManager& manager, const EntityRegistry& entities,
                      const SpatialHashGrid& spatial, std::chrono::seconds timeout,
                      ReplicationLoadMetrics& metrics) {
    PhaseResult result;
    const auto phase_start = std::chrono::steady_clock::now();
    for (auto& client : clients) {
        client.target_sequence = 0;
        client.phase_done = false;
        if (!client.connection->connected() || !client.receiver) continue;
        const auto batch = manager.build(client.id, entities, spatial);
        const auto chunks = BinaryReplicationCodec::encode(batch);
        for (const auto& chunk : chunks) result.payload_bytes += chunk.size();
        result.chunks += chunks.size();
        const auto sent = send_replication_batch(server, manager, client.id,
                                                  client.connection->session_id(), batch);
        if (!sent.complete()) {
            std::cerr << label << ": failed to queue batch for client " << client.id.value
                      << " (accepted " << sent.accepted_chunks << "/" << sent.total_chunks
                      << ", status=" << static_cast<int>(sent.status) << ")\n";
            return result;
        }
        client.target_sequence = batch.sequence;
        client.sent_at = std::chrono::steady_clock::now();
        metrics.record_sent(client.id.value, client.sent_at);
    }
    const auto deadline = phase_start + timeout;
    for (;;) {
        pump(server, clients, &metrics);
        bool complete = true;
        for (const auto& client : clients) {
            if (client.target_sequence != 0 && !client.phase_done) { complete = false; break; }
        }
        if (complete) { result.success = true; break; }
        if (std::chrono::steady_clock::now() >= deadline) break;
    }
    const auto end = std::chrono::steady_clock::now();
    result.elapsed_seconds = std::chrono::duration<double>(end - phase_start).count();
    for (auto& client : clients) {
        if (client.target_sequence == 0) continue;
        if (client.phase_done) {
            result.latency_ms.push_back(std::chrono::duration<double, std::milli>(
                client.applied_at - client.sent_at).count());
        } else {
            metrics.record_ack_timeout(client.id.value);
        }
    }
    std::cout << label << ": " << (result.success ? "delivered" : "TIMEOUT")
              << " | " << result.chunks << " DWRP chunks | "
              << result.payload_bytes << " payload bytes | "
              << std::fixed << std::setprecision(2)
              << (result.elapsed_seconds > 0 ? result.payload_bytes / result.elapsed_seconds / 1048576.0 : 0.0)
              << " MiB/s | latency p50/p95/p99 "
              << percentile(result.latency_ms, .50) << "/"
              << percentile(result.latency_ms, .95) << "/"
              << percentile(result.latency_ms, .99) << " ms | applied "
              << result.latency_ms.size() << "/" << clients.size() << "\n";
    return result;
}
}

int main(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help") {
            std::cout << "dwe_replication_loadgen [--clients N] [--entities N] [--ticks N] [--timeout SEC]\n"
                         "Runs a real UDP loopback server/client workload and measures sustained DWRP delivery.\n";
            return EXIT_SUCCESS;
        }
        if ((arg == "--clients" || arg == "--entities" || arg == "--ticks" || arg == "--timeout") && i + 1 < argc) {
            std::size_t value{};
            if (!parse_size(argv[++i], value)) {
                std::cerr << "Invalid positive integer for " << arg << "\n";
                return EXIT_FAILURE;
            }
            if (arg == "--clients") options.clients = value;
            else if (arg == "--entities") options.entities = value;
            else if (arg == "--ticks") {
                if (value > 10000) {
                    std::cerr << "--ticks must be <= 10000\n";
                    return EXIT_FAILURE;
                }
                options.ticks = value;
            } else {
                if (value > 600) {
                    std::cerr << "--timeout must be <= 600 seconds\n";
                    return EXIT_FAILURE;
                }
                options.timeout = std::chrono::seconds(static_cast<std::chrono::seconds::rep>(value));
            }
        } else {
            std::cerr << "Unknown or incomplete argument: " << arg << "\n";
            return EXIT_FAILURE;
        }
    }
    if (options.clients > 10000 || options.entities > 100000) {
        std::cerr << "Safety limit: clients <= 10000 and entities <= 100000\n";
        return EXIT_FAILURE;
    }

    ServerConfig server_config;
    server_config.port = 0;
    server_config.receive_timeout_ms = 0;
    server_config.max_datagrams_per_poll = 8192;
    server_config.echo = false;
    server_config.connection.max_sessions = options.clients + 16;
    server_config.connection.rate = RateLimitConfig::unlimited();
    Server server(std::make_unique<UdpTransport>(), server_config);
    std::string error;
    if (!server.start(&error)) {
        std::cerr << "Could not start loopback UDP server: " << error << "\n";
        return EXIT_FAILURE;
    }

    std::vector<Client> clients;
    clients.reserve(options.clients);
    std::unordered_map<std::uint16_t, std::size_t> client_by_port;
    for (std::size_t i = 0; i < options.clients; ++i) {
        Client client;
        client.transport = std::make_unique<UdpTransport>();
        if (!client.transport->open(0, &error)) {
            std::cerr << "Could not open client UDP socket " << i << ": " << error << "\n";
            return EXIT_FAILURE;
        }
        ClientConfig config;
        config.host = "127.0.0.1";
        config.port = server.port();
        client.connection = std::make_unique<ClientConnection>(*client.transport, config);
        client.id = ClientID{static_cast<std::uint64_t>(i + 1)};
        client_by_port.emplace(client.transport->local_port(), i);
        client.connection->connect();
        clients.push_back(std::move(client));
    }

    ReplicationManager manager;
    std::size_t connected = 0;
    const auto handshake_deadline = std::chrono::steady_clock::now() + options.timeout;
    while (connected < clients.size() && std::chrono::steady_clock::now() < handshake_deadline) {
        pump(server, clients);
        for (const auto& session : server.connections().take_connected()) {
            const auto found = client_by_port.find(session.endpoint.port);
            if (found == client_by_port.end()) continue;
            auto& client = clients[found->second];
            if (!client.receiver && client.connection->session_id() == session.session_id) {
                client.receiver = std::make_unique<ReplicationClientReceiver>(session.session_id);
                if (!manager.add_client(client.id, {0, 0, 0}, 500.0)) {
                    std::cerr << "Could not register replication client " << client.id.value << "\n";
                    return EXIT_FAILURE;
                }
                ++connected;
            }
        }
    }
    std::cout << "DWRP UDP benchmark | requested clients=" << options.clients
              << " connected=" << connected << " entities=" << options.entities
              << " server_port=" << server.port() << "\n";
    if (connected != clients.size()) {
        std::cerr << "Handshake timeout: " << connected << "/" << clients.size() << " connected\n";
        return EXIT_FAILURE;
    }

    EntityRegistry registry;
    SpatialHashGrid spatial(100.0);
    std::vector<EntityID> entity_ids;
    entity_ids.reserve(options.entities);
    for (std::size_t i = 0; i < options.entities; ++i) {
        const Vec3 position{static_cast<double>(i % 32) * 10.0,
                            static_cast<double>((i / 32) % 32) * 10.0,
                            static_cast<double>(i / 1024) * 10.0};
        const auto id = registry.create(EntityType::Actor, WorldID{1}, RegionID{1}, position);
        spatial.upsert(id, position);
        entity_ids.push_back(id);
    }

    ReplicationLoadMetrics metrics;
    for (const auto& client : clients) metrics.add_client(client.id.value);

    const auto snapshot = run_phase("Snapshot", server, clients, manager, registry, spatial,
                                    options.timeout, metrics);
    if (!snapshot.success) return EXIT_FAILURE;

    const auto changed = std::min<std::size_t>(entity_ids.size(), 32);
    bool sustained_success = true;
    for (std::size_t tick = 0; tick < options.ticks; ++tick) {
        for (std::size_t i = 0; i < changed; ++i) {
            const double x = 250.0 + static_cast<double>(i) +
                             static_cast<double>(tick + 1) * 0.25;
            const Vec3 position{x, 10.0, 0.0};
            registry.update(entity_ids[i], position, {1.0, 0.0, 0.0});
            spatial.upsert(entity_ids[i], position);
        }
        const auto label = std::string("Delta tick ") + std::to_string(tick + 1);
        const auto delta = run_phase(label.c_str(), server, clients, manager, registry,
                                     spatial, options.timeout, metrics);
        if (!delta.success) {
            sustained_success = false;
            break;
        }
    }

    std::size_t slow_clients = 0;
    double max_ack_ewma_ms = 0.0;
    for (const auto& client : clients) {
        const auto value = metrics.snapshot(client.id.value);
        if (!value) continue;
        if (metrics.is_slow(client.id.value)) ++slow_clients;
        max_ack_ewma_ms = std::max(max_ack_ewma_ms, value->ewma_ack_latency_ms);
    }
    std::cout << "Sustained telemetry: ticks=" << options.ticks
              << " slow_clients=" << slow_clients << "/" << clients.size()
              << " max_ack_ewma=" << std::fixed << std::setprecision(2)
              << max_ack_ewma_ms << " ms\n";
    const auto& stats = server.stats();
    std::cout << "Server transport: sent " << stats.packets_sent << " packets / "
              << stats.bytes_sent << " bytes; received " << stats.datagrams_received
              << " datagrams / " << stats.bytes_received << " bytes; send failures "
              << stats.send_failures << "\n";

    for (auto& client : clients) client.connection->disconnect();
    const auto close_deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < close_deadline) {
        pump(server, clients);
        bool closed = true;
        for (const auto& client : clients)
            if (!client.connection->finished()) { closed = false; break; }
        if (closed) break;
    }
    return sustained_success ? EXIT_SUCCESS : EXIT_FAILURE;
}
