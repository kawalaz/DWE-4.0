#include "dwe/world/OpenSslMtlsControlPlane.h"
#include "dwe/world/ControlPlaneService.h"
#include "dwe/world/OpenSslMtlsPeerRegistry.h"

#include <openssl/ec.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cerrno>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace dwe::world;

namespace {
bool add_extension(X509* cert, X509* issuer, int nid, const std::string& value) {
    X509V3_CTX context{};
    X509V3_set_ctx(&context, issuer, cert, nullptr, nullptr, 0);
    X509_EXTENSION* extension = X509V3_EXT_conf_nid(
        nullptr, &context, nid, const_cast<char*>(value.c_str()));
    if (!extension) return false;
    const bool ok = X509_add_ext(cert, extension, -1) == 1;
    X509_EXTENSION_free(extension);
    return ok;
}

EVP_PKEY* make_key() {
    EVP_PKEY_CTX* context = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    if (!context) return nullptr;
    EVP_PKEY* key = nullptr;
    const bool ok = EVP_PKEY_keygen_init(context) > 0 &&
        EVP_PKEY_CTX_set_ec_paramgen_curve_nid(context, NID_X9_62_prime256v1) > 0 &&
        EVP_PKEY_keygen(context, &key) > 0;
    EVP_PKEY_CTX_free(context);
    if (!ok) { EVP_PKEY_free(key); return nullptr; }
    return key;
}

X509* make_certificate(EVP_PKEY* subject_key, X509* issuer,
                       EVP_PKEY* issuer_key, long serial,
                       const std::string& common_name,
                       const std::string& uri, bool is_ca) {
    X509* cert = X509_new();
    if (!cert) return nullptr;
    X509_set_version(cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert), serial);
    X509_gmtime_adj(X509_getm_notBefore(cert), -60);
    X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
    X509_set_pubkey(cert, subject_key);
    X509_NAME* subject = X509_get_subject_name(cert);
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>(common_name.c_str()), -1, -1, 0);
    X509_set_issuer_name(cert, issuer ? X509_get_subject_name(issuer) : subject);
    bool ok = false;
    if (is_ca) {
        ok = add_extension(cert, cert, NID_basic_constraints, "critical,CA:TRUE") &&
             add_extension(cert, cert, NID_key_usage, "critical,keyCertSign,cRLSign");
    } else {
        ok = add_extension(cert, issuer, NID_basic_constraints, "critical,CA:FALSE") &&
             add_extension(cert, issuer, NID_key_usage, "critical,digitalSignature,keyEncipherment") &&
             add_extension(cert, issuer, NID_ext_key_usage, "clientAuth,serverAuth") &&
             add_extension(cert, issuer, NID_subject_alt_name, "URI:" + uri);
    }
    ok = ok && X509_sign(cert, issuer_key ? issuer_key : subject_key, EVP_sha256()) > 0;
    if (!ok) { X509_free(cert); return nullptr; }
    return cert;
}

bool write_pem(const std::filesystem::path& path, X509* cert) {
    BIO* file = BIO_new_file(path.string().c_str(), "w");
    const bool ok = file && PEM_write_bio_X509(file, cert) == 1;
    BIO_free(file);
    return ok;
}
bool write_key(const std::filesystem::path& path, EVP_PKEY* key) {
    BIO* file = BIO_new_file(path.string().c_str(), "w");
    const bool ok = file && PEM_write_bio_PrivateKey(file, key, nullptr, nullptr, 0, nullptr, nullptr) == 1;
    BIO_free(file);
    return ok;
}

OpenSslMtlsControlPlaneLimits test_limits() {
    OpenSslMtlsControlPlaneLimits limits;
    limits.max_peers = 4;
    limits.max_accepts_per_poll = 4;
    limits.max_events_per_poll = 16;
    limits.max_event_bytes_per_poll = 2u * 1024u * 1024u;
    limits.max_global_pending_bytes = 4u * 1024u * 1024u;
    limits.handshake_timeout = std::chrono::seconds(5);
    limits.connect_timeout = std::chrono::seconds(5);
    return limits;
}

int run_server(const char* ca, const char* cert, const char* key,
               const char* port_file, bool rotate_server_context = true,
               std::size_t client_count = 2,
               bool expect_replacement = true,
               bool abort_first_peer = false,
               std::size_t abort_reconnects = 1) {
    const auto configure_server = [&](SSL_CTX* context) {
        OpenSslMtlsConfig config;
        config.certificate_chain_file = cert;
        config.private_key_file = key;
        config.trust_bundle_file = ca;
        std::string error;
        return OpenSslMtlsPeerRegistry::configure_server_context(context, config, &error);
    };
    SSL_CTX* context = SSL_CTX_new(TLS_server_method());
    if (!context) return 10;
    if (!configure_server(context)) { SSL_CTX_free(context); return 11; }
    OpenSslMtlsPeerRegistry registry(4);
    const MtlsServerIdentityMap identities{
        {"spiffe://dwe/server/11", ServerID{11}},
        {"spiffe://dwe/server/12", ServerID{12}}};
    auto manager = std::make_unique<OpenSslMtlsControlPlane>(
        context, nullptr, registry, identities, test_limits());
    SSL_CTX_free(context);
    std::string error;
    if (!manager->listen("127.0.0.1", 0, 16, &error)) return 12;
    const auto port = manager->listening_port();
    ControlPlaneServiceLimits service_limits;
    service_limits.poll_interval = std::chrono::milliseconds(1);
    service_limits.tls_rotation_grace_period = std::chrono::milliseconds(10);
    ControlPlaneService service(std::move(manager), service_limits, test_limits());
    if (!service.start()) return 13;
    {
        std::ofstream port_out(port_file, std::ios::trunc);
        if (!port_out) { service.stop(); return 14; }
        port_out << port << std::endl;
    }

    std::vector<std::pair<ServerID, dwe::core::SessionId>> original_sessions;
    std::vector<std::pair<ServerID, dwe::core::SessionId>> observed_authenticated_sessions;
    std::vector<std::pair<ServerID, dwe::core::SessionId>> replacement_sessions;
    std::vector<dwe::core::SessionId> retirement_started_sessions;
    std::vector<dwe::core::SessionId> disconnected_original_sessions;
    std::vector<dwe::core::SessionId> aborted_sessions;
    std::vector<std::pair<ServerID, dwe::core::SessionId>> pending_ping_sessions;
    std::vector<std::pair<dwe::core::SessionId, std::size_t>> ping_counts;
    std::vector<std::pair<dwe::core::SessionId, std::size_t>> retirement_event_counts;
    std::size_t received_pings = 0;
    std::vector<dwe::core::SessionId> received_ping_sessions;
    bool rotation_requested = false;
    std::size_t rotation_completed_events = 0;
    bool retirement_preceded_reauthentication = true;
    const auto contains_session = [](const auto& sessions, dwe::core::SessionId session) {
        return std::find(sessions.begin(), sessions.end(), session) != sessions.end();
    };
    const auto is_original_session = [&](dwe::core::SessionId session) {
        return std::any_of(original_sessions.begin(), original_sessions.end(),
            [&](const auto& entry) { return entry.second == session; });
    };
    const auto original_for_server = [&](ServerID server) {
        return std::find_if(original_sessions.begin(), original_sessions.end(),
            [&](const auto& entry) { return entry.first == server; });
    };
    const auto increment_count = [](auto& counts, dwe::core::SessionId session) {
        const auto found = std::find_if(counts.begin(), counts.end(),
            [&](const auto& entry) { return entry.first == session; });
        if (found == counts.end()) counts.emplace_back(session, 1);
        else ++found->second;
    };
    const auto count_for_session = [](const auto& counts, dwe::core::SessionId session) {
        const auto found = std::find_if(counts.begin(), counts.end(),
            [&](const auto& entry) { return entry.first == session; });
        return found == counts.end() ? std::size_t{0} : found->second;
    };
    const auto process_ping = [&](ServerID server, dwe::core::SessionId session) {
        ++received_pings;
        received_ping_sessions.push_back(session);
        increment_count(ping_counts, session);
        if (!service.queue(session, {
                ServerControlFrameKind::Status, {0x50, 0x4f, 0x4e, 0x47}}))
            return false;
        if (abort_first_peer && server == ServerID{11} &&
            aborted_sessions.size() < abort_reconnects &&
            !contains_session(aborted_sessions, session)) {
            if (!service.abort_inbound_peer(ServerID{11})) return false;
            aborted_sessions.push_back(session);
        }
        if (rotate_server_context && !rotation_requested) {
            SSL_CTX* replacement = SSL_CTX_new(TLS_server_method());
            if (!replacement || !configure_server(replacement)) {
                SSL_CTX_free(replacement);
                return false;
            }
            const bool accepted = service.rotate_tls_contexts(replacement, nullptr);
            SSL_CTX_free(replacement);
            if (!accepted) return false;
            rotation_requested = true;
        }
        return true;
    };

    const std::size_t expected_registry_size = abort_first_peer
        ? 0 : (expect_replacement ? client_count : 0);
    // Clients may exit immediately after receiving their final pong. Preserve the
    // peak authenticated-session count rather than requiring sockets to remain open
    // until the server process finishes its assertions.
    std::size_t max_registry_size = registry.size();
    // Keep targets alive beyond the client-side retry/rotation windows. The
    // concurrent outbound-rotation scenario can spend most of its 22-second
    // client deadline waiting for both replacement sessions and their pongs.
    const bool extended_observation_window =
        (abort_first_peer && abort_reconnects > 1) ||
        (!rotate_server_context && expect_replacement && client_count > 1);
    const auto deadline = std::chrono::steady_clock::now() +
        (extended_observation_window
            ? std::chrono::seconds(35) : std::chrono::seconds(25));
    while (std::chrono::steady_clock::now() < deadline &&
           (original_sessions.size() < client_count ||
            replacement_sessions.size() < (abort_first_peer ? abort_reconnects :
                (expect_replacement ? client_count : 0)) ||
            received_pings < (expect_replacement ? client_count +
                (abort_first_peer ? abort_reconnects : client_count) : client_count) ||
            disconnected_original_sessions.size() <
                (abort_first_peer ? abort_reconnects : client_count) ||
            (rotate_server_context &&
             (retirement_started_sessions.size() < client_count || rotation_completed_events != 1)) ||
            max_registry_size < expected_registry_size)) {
        for (const auto& event : service.drain_events(32)) {
            if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated) {
                observed_authenticated_sessions.emplace_back(event.server, event.session);
                if ((event.server != ServerID{11} && event.server != ServerID{12}) ||
                    event.session == 0) {
                    service.stop();
                    return 15;
                }
                const auto original = original_for_server(event.server);
                if (original == original_sessions.end()) {
                    original_sessions.emplace_back(event.server, event.session);
                } else if (original->second != event.session) {
                    const auto replacement = std::find_if(
                        replacement_sessions.begin(), replacement_sessions.end(),
                        [&](const auto& entry) { return entry.first == event.server; });
                    if (replacement != replacement_sessions.end() && !abort_first_peer) {
                        service.stop();
                        return 16;
                    }
                    if ((rotate_server_context &&
                         !contains_session(retirement_started_sessions, original->second)) ||
                        (!rotate_server_context && abort_first_peer &&
                         !aborted_sessions.empty() &&
                         !contains_session(disconnected_original_sessions,
                                           aborted_sessions.back())) ||
                        (!rotate_server_context && !abort_first_peer &&
                         !contains_session(disconnected_original_sessions, original->second)))
                        retirement_preceded_reauthentication = false;
                    // A repeated transport-loss scenario has more than one replacement
                    // for the same ServerID. Preserve every distinct session so the
                    // target-side assertions can account for each reconnect independently.
                    if (replacement == replacement_sessions.end() || abort_first_peer)
                        replacement_sessions.emplace_back(event.server, event.session);
                }
            }

            if (event.kind == ControlPlaneServiceEventKind::FrameReceived &&
                event.frame.kind == ServerControlFrameKind::Status &&
                event.frame.payload == std::vector<std::uint8_t>{0x50, 0x49, 0x4e, 0x47}) {
                if (original_sessions.size() < client_count) {
                    pending_ping_sessions.emplace_back(event.server, event.session);
                } else if (!process_ping(event.server, event.session)) {
                    service.stop();
                    return 17;
                }
            }

            if (original_sessions.size() == client_count && !pending_ping_sessions.empty()) {
                auto pending = std::move(pending_ping_sessions);
                pending_ping_sessions.clear();
                for (const auto& [server, session] : pending) {
                    if (!process_ping(server, session)) {
                        service.stop();
                        return 18;
                    }
                }
            }

            if (event.kind == ControlPlaneServiceEventKind::TlsContextsRotated &&
                event.message.find("2 authenticated inbound session(s)") !=
                    std::string::npos)
                ++rotation_completed_events;

            if (event.kind == ControlPlaneServiceEventKind::PeerRetirementStarted) {
                const auto original = std::find_if(
                    original_sessions.begin(), original_sessions.end(),
                    [&](const auto& entry) {
                        return entry.first == event.server && entry.second == event.session;
                    });
                if (original != original_sessions.end()) {
                    increment_count(retirement_event_counts, event.session);
                    if (!contains_session(retirement_started_sessions, event.session))
                        retirement_started_sessions.push_back(event.session);
                }
            }

            if (event.kind == ControlPlaneServiceEventKind::PeerDisconnected ||
                event.kind == ControlPlaneServiceEventKind::PeerRetired) {
                if ((abort_first_peer
                         ? contains_session(aborted_sessions, event.session)
                         : is_original_session(event.session)) &&
                    (!rotate_server_context ||
                     contains_session(retirement_started_sessions, event.session)) &&
                    !contains_session(disconnected_original_sessions, event.session))
                    disconnected_original_sessions.push_back(event.session);
            }
        }
        max_registry_size = std::max(max_registry_size, registry.size());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    bool every_peer_exchanged_once_per_session = true;
    bool every_old_session_retired_exactly_once = true;
    for (const auto& original : original_sessions) {
        every_peer_exchanged_once_per_session =
            every_peer_exchanged_once_per_session &&
            count_for_session(ping_counts, original.second) == 1;
        if (rotate_server_context)
            every_old_session_retired_exactly_once =
                every_old_session_retired_exactly_once &&
                count_for_session(retirement_event_counts, original.second) == 1;
    }
    for (const auto& replacement : replacement_sessions)
        every_peer_exchanged_once_per_session =
            every_peer_exchanged_once_per_session &&
            count_for_session(ping_counts, replacement.second) == 1;

    const bool success = original_sessions.size() == client_count &&
        replacement_sessions.size() == (abort_first_peer ? abort_reconnects :
            (expect_replacement ? client_count : 0)) &&
        received_pings == (expect_replacement ? client_count +
            (abort_first_peer ? abort_reconnects : client_count) : client_count) &&
        every_peer_exchanged_once_per_session &&
        every_old_session_retired_exactly_once &&
        (!rotate_server_context ||
         (retirement_started_sessions.size() == client_count &&
          rotation_requested && rotation_completed_events == 1)) &&
        retirement_preceded_reauthentication &&
        disconnected_original_sessions.size() ==
            (abort_first_peer ? abort_reconnects : client_count) &&
        max_registry_size >= expected_registry_size;
    if (!success) {
        std::ostringstream diagnostics;
        diagnostics << "server multi-peer rotation diagnostics: original="
                    << original_sessions.size()
                    << " replacement=" << replacement_sessions.size()
                    << " pings=" << received_pings
                    << " retirement_started=" << retirement_started_sessions.size()
                    << " disconnected_original=" << disconnected_original_sessions.size()
                    << " exact_retirement_events=" << every_old_session_retired_exactly_once
                    << " per_session_exchange=" << every_peer_exchanged_once_per_session
                    << " rotation_requested=" << rotation_requested
                    << " rotation_completed_events=" << rotation_completed_events
                    << " retirement_preceded_reauthentication="
                    << retirement_preceded_reauthentication
                    << " registry_size=" << registry.size()
                    << " max_registry_size=" << max_registry_size
                    << " expected_registry_size=" << expected_registry_size
                    << " ping_sessions=";
        for (const auto session : received_ping_sessions) diagnostics << session << ',';
        diagnostics << " aborted_sessions=";
        for (const auto session : aborted_sessions) diagnostics << session << ',';
        diagnostics << " authenticated_sessions=";
        for (const auto& [server, session] : observed_authenticated_sessions)
            diagnostics << server.value << ':' << session << ',';
        diagnostics << '\\n';
        std::cerr << diagnostics.str();
        // Windows child processes are launched without inherited stdio handles;
        // persist diagnostics beside the port file so the parent test can report them.
        std::ofstream diagnostic_file(std::string(port_file) + ".diagnostics",
                                      std::ios::trunc);
        if (diagnostic_file) diagnostic_file << diagnostics.str();
    }
    service.stop();
    return success ? 0 : 19;
}
int run_client_multi_peer(const char* ca, const char* cert, const char* key,
                           const char* first_port_file, const char* second_port_file,
                           bool reconnect_one_peer) {
    const auto read_port = [](const char* path) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            std::ifstream input(path);
            unsigned value = 0;
            if (input >> value && value > 0 && value <= 65535)
                return static_cast<std::uint16_t>(value);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return std::uint16_t{0};
    };
    const auto first_port = read_port(first_port_file);
    const auto second_port = read_port(second_port_file);
    if (!first_port || !second_port || first_port == second_port) return 40;

    const auto configure_client = [&](SSL_CTX* context) {
        OpenSslMtlsConfig config;
        config.certificate_chain_file = cert;
        config.private_key_file = key;
        config.trust_bundle_file = ca;
        std::string error;
        return OpenSslMtlsPeerRegistry::configure_client_context(context, config, &error);
    };

    SSL_CTX* context = SSL_CTX_new(TLS_client_method());
    if (!context) return 41;
    if (!configure_client(context)) {
        SSL_CTX_free(context);
        return 42;
    }

    OpenSslMtlsPeerRegistry registry(4);
    const MtlsServerIdentityMap identities{
        {"spiffe://dwe/server/10", ServerID{10}},
        {"spiffe://dwe/server/12", ServerID{12}}};
    auto manager = std::make_unique<OpenSslMtlsControlPlane>(
        nullptr, context, registry, identities, test_limits());
    SSL_CTX_free(context);

    ControlPlaneServiceLimits service_limits;
    service_limits.poll_interval = std::chrono::milliseconds(1);
    service_limits.tls_rotation_grace_period = std::chrono::milliseconds(10);
    ControlPlaneService service(std::move(manager), service_limits, test_limits());
    if (!service.start()) return 43;
    if (!service.connect_peer("127.0.0.1", first_port, ServerID{10}, "localhost") ||
        !service.connect_peer("127.0.0.1", second_port, ServerID{12}, "localhost")) {
        service.stop();
        return 44;
    }

    struct PeerProgress {
        ServerID server{};
        dwe::core::SessionId original{0};
        dwe::core::SessionId replacement{0};
        bool original_authenticated{false};
        bool replacement_authenticated{false};
        bool original_ping_sent{false};
        bool replacement_ping_sent{false};
        std::size_t original_pongs{0};
        std::size_t replacement_pongs{0};
        std::size_t retirement_started{0};
    };
    PeerProgress peers[2]{{ServerID{10}}, {ServerID{12}}};
    bool rotation_requested = false;
    std::size_t rotation_completed_events = 0;
    bool retirement_preceded_reauthentication = true;
    bool stable_peer_disconnected = false;
    bool failed_peer_disconnected = false;
    bool retry_reset = false;
    bool transport_loss_accounted = false;
    bool stable_peer_health_is_clean = false;
    std::uint64_t last_reconnect_attempts = 0;
    std::uint64_t last_successful_reauthentications = 0;
    const auto stop = std::chrono::steady_clock::now() + std::chrono::seconds(22);

    while (std::chrono::steady_clock::now() < stop) {
        for (const auto& event : service.drain_events(64)) {
            if (event.kind == ControlPlaneServiceEventKind::PeerConnectFailed) {
                const auto health = service.health();
                const auto peer_health = service.peer_health();
                const auto failed_peer = std::find_if(peer_health.begin(), peer_health.end(),
                    [&](const ControlPlanePeerHealth& value) {
                        return value.server == event.server;
                    });
                std::cerr << "multi-peer client connect failed for ServerID "
                          << event.server.value << ": " << event.message
                          << " desired=" << health.desired_peers
                          << " active=" << health.active_desired_peers;
                if (failed_peer != peer_health.end()) {
                    std::cerr << " retries=" << failed_peer->retry_attempts
                              << " disconnects=" << failed_peer->disconnect_count
                              << " connect_failures=" << failed_peer->connect_failure_count
                              << " last_failure=" << failed_peer->last_failure_message;
                }
                std::cerr << '\n';
                service.stop();
                return 45;
            }
            if (event.kind == ControlPlaneServiceEventKind::TlsContextsRotated &&
                event.message.find("2 authenticated outbound session(s)") !=
                    std::string::npos) {
                ++rotation_completed_events;
                continue;
            }
            auto peer = std::find_if(std::begin(peers), std::end(peers),
                [&](const PeerProgress& value) { return value.server == event.server; });
            if (peer == std::end(peers)) continue;

            if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated) {
                if (event.session == 0 ||
                    !service.authenticated_peer(event.session).has_value()) {
                    service.stop();
                    return 46;
                }
                if (!peer->original_authenticated) {
                    peer->original = event.session;
                    peer->original_authenticated = true;
                } else if (event.session != peer->original) {
                    if (reconnect_one_peer
                            ? !failed_peer_disconnected
                            : peer->retirement_started != 1)
                        retirement_preceded_reauthentication = false;
                    if (peer->replacement_authenticated) {
                        service.stop();
                        return 47;
                    }
                    peer->replacement = event.session;
                    peer->replacement_authenticated = true;
                }
            } else if (event.kind == ControlPlaneServiceEventKind::PeerRetirementStarted &&
                       event.session == peer->original) {
                ++peer->retirement_started;
            } else if (event.kind == ControlPlaneServiceEventKind::PeerDisconnected &&
                       peer->server == ServerID{12} && event.session == peer->original) {
                stable_peer_disconnected = true;
            } else if (event.kind == ControlPlaneServiceEventKind::PeerDisconnected &&
                       reconnect_one_peer && peer->server == ServerID{10} &&
                       event.session == peer->original) {
                failed_peer_disconnected = true;
            } else if (event.kind == ControlPlaneServiceEventKind::FrameReceived &&
                       event.frame.kind == ServerControlFrameKind::Status &&
                       event.frame.payload ==
                           std::vector<std::uint8_t>{0x50, 0x4f, 0x4e, 0x47}) {
                if (event.session == peer->original) ++peer->original_pongs;
                else if (event.session == peer->replacement) ++peer->replacement_pongs;
            }
        }

        for (auto& peer : peers) {
            if (peer.original_authenticated && !peer.original_ping_sent) {
                peer.original_ping_sent = service.queue(peer.original, {
                    ServerControlFrameKind::Status, {0x50, 0x49, 0x4e, 0x47}});
                if (!peer.original_ping_sent) {
                    service.stop();
                    return 48;
                }
            }
        }

        if (!rotation_requested && peers[0].original_pongs == 1 &&
            peers[1].original_pongs == 1) {
            if (reconnect_one_peer) {
                rotation_requested = failed_peer_disconnected;
            } else {
            SSL_CTX* replacement = SSL_CTX_new(TLS_client_method());
            if (!replacement || !configure_client(replacement)) {
                SSL_CTX_free(replacement);
                service.stop();
                return 49;
            }
            rotation_requested = service.rotate_tls_contexts(nullptr, replacement);
            SSL_CTX_free(replacement);
            if (!rotation_requested) {
                service.stop();
                return 50;
            }
            }
        }

        for (auto& peer : peers) {
            if (peer.replacement_authenticated &&
                (!reconnect_one_peer || peer.server == ServerID{10}) &&
                !peer.replacement_ping_sent) {
                peer.replacement_ping_sent = service.queue(peer.replacement, {
                    ServerControlFrameKind::Status, {0x50, 0x49, 0x4e, 0x47}});
                if (!peer.replacement_ping_sent) {
                    service.stop();
                    return 51;
                }
            }
        }

        const auto service_health = service.health();
        const auto peer_health = service.peer_health();
        const auto peer10_health = std::find_if(peer_health.begin(), peer_health.end(),
            [](const ControlPlanePeerHealth& value) { return value.server == ServerID{10}; });
        retry_reset = peer10_health != peer_health.end() &&
            peer10_health->retry_attempts == 0;
        last_reconnect_attempts = service_health.reconnect_attempts;
        last_successful_reauthentications = service_health.successful_reauthentications;
        const auto peer12_health = std::find_if(peer_health.begin(), peer_health.end(),
            [](const ControlPlanePeerHealth& value) { return value.server == ServerID{12}; });
        transport_loss_accounted = peer10_health != peer_health.end() &&
            peer10_health->disconnect_count == 1 &&
            peer10_health->connect_failure_count == 0 &&
            peer10_health->last_failure == ControlPlanePeerFailureKind::TransportClosed &&
            last_reconnect_attempts == 1 &&
            last_successful_reauthentications == 1;
        stable_peer_health_is_clean = peer12_health != peer_health.end() &&
            peer12_health->state == ControlPlanePeerState::Connected &&
            peer12_health->session == peers[1].original &&
            peer12_health->disconnect_count == 0 &&
            peer12_health->connect_failure_count == 0;
        const bool complete = rotation_requested &&
            rotation_completed_events == (reconnect_one_peer ? 0u : 1u) &&
            peers[0].original_authenticated && peers[1].original_authenticated &&
            peers[0].replacement_authenticated &&
            (reconnect_one_peer ? !peers[1].replacement_authenticated
                                : peers[1].replacement_authenticated) &&
            peers[0].original_ping_sent && peers[1].original_ping_sent &&
            peers[0].replacement_ping_sent &&
            (reconnect_one_peer ? !peers[1].replacement_ping_sent
                                : peers[1].replacement_ping_sent) &&
            peers[0].original_pongs == 1 && peers[1].original_pongs == 1 &&
            peers[0].replacement_pongs == 1 &&
            (reconnect_one_peer ? peers[1].replacement_pongs == 0
                                : peers[1].replacement_pongs == 1) &&
            peers[0].retirement_started == (reconnect_one_peer ? 0u : 1u) &&
            peers[1].retirement_started == (reconnect_one_peer ? 0u : 1u) &&
            (!reconnect_one_peer ||
             (failed_peer_disconnected && !stable_peer_disconnected && retry_reset &&
              transport_loss_accounted && stable_peer_health_is_clean)) &&
            service_health.desired_peers == 2 &&
            service_health.active_desired_peers == 2 &&
            retirement_preceded_reauthentication;
        if (complete) {
            service.stop();
            return registry.size() == 0 ? 0 : 52;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::cerr << "single-service multi-peer rotation diagnostics:"
              << " peer10_auth=" << peers[0].original_authenticated
              << " peer12_auth=" << peers[1].original_authenticated
              << " peer10_reauth=" << peers[0].replacement_authenticated
              << " peer12_reauth=" << peers[1].replacement_authenticated
              << " peer10_retirements=" << peers[0].retirement_started
              << " peer12_retirements=" << peers[1].retirement_started
              << " transport_loss_accounted=" << transport_loss_accounted
              << " reconnect_attempts=" << last_reconnect_attempts
              << " successful_reauthentications=" << last_successful_reauthentications
              << " stable_peer_health_is_clean=" << stable_peer_health_is_clean
              << " stable_peer_disconnected=" << stable_peer_disconnected
              << " failed_peer_disconnected=" << failed_peer_disconnected
              << " retry_reset=" << retry_reset
              << " pongs10=" << peers[0].original_pongs << "/"
              << peers[0].replacement_pongs
              << " pongs12=" << peers[1].original_pongs << "/"
              << peers[1].replacement_pongs
              << " rotation=" << rotation_requested << "/events:"
              << rotation_completed_events
              << " ordered=" << retirement_preceded_reauthentication << '\n';
    service.stop();
    return 53;
}


int run_client_multi_peer_repeated(const char* ca, const char* cert, const char* key,
                                   const char* first_port_file,
                                   const char* second_port_file,
                                   std::size_t expected_reconnects) {
    const auto read_port = [](const char* path) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            std::ifstream input(path);
            unsigned value = 0;
            if (input >> value && value > 0 && value <= 65535)
                return static_cast<std::uint16_t>(value);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return std::uint16_t{0};
    };
    const auto first_port = read_port(first_port_file);
    const auto second_port = read_port(second_port_file);
    if (!first_port || !second_port || first_port == second_port || expected_reconnects == 0)
        return 60;

    OpenSslMtlsConfig config;
    config.certificate_chain_file = cert;
    config.private_key_file = key;
    config.trust_bundle_file = ca;
    SSL_CTX* context = SSL_CTX_new(TLS_client_method());
    if (!context) return 61;
    std::string error;
    if (!OpenSslMtlsPeerRegistry::configure_client_context(context, config, &error)) {
        SSL_CTX_free(context);
        return 62;
    }

    OpenSslMtlsPeerRegistry registry(4);
    const MtlsServerIdentityMap identities{
        {"spiffe://dwe/server/10", ServerID{10}},
        {"spiffe://dwe/server/12", ServerID{12}}};
    auto manager = std::make_unique<OpenSslMtlsControlPlane>(
        nullptr, context, registry, identities, test_limits());
    SSL_CTX_free(context);

    ControlPlaneServiceLimits limits;
    limits.poll_interval = std::chrono::milliseconds(1);
    limits.tls_rotation_grace_period = std::chrono::milliseconds(10);
    ControlPlaneService service(std::move(manager), limits, test_limits());
    if (!service.start()) return 63;
    if (!service.connect_peer("127.0.0.1", first_port, ServerID{10}, "localhost") ||
        !service.connect_peer("127.0.0.1", second_port, ServerID{12}, "localhost")) {
        service.stop();
        return 64;
    }

    std::vector<dwe::core::SessionId> peer10_sessions;
    std::vector<dwe::core::SessionId> peer10_disconnected;
    std::vector<dwe::core::SessionId> pinged_sessions;
    dwe::core::SessionId stable_peer12_session = 0;
    std::size_t stable_peer12_pongs = 0;
    std::size_t peer10_pongs = 0;
    dwe::core::SessionId final_peer10_pong_session = 0;
    bool stable_peer12_ping_sent = false;
    bool unexpected_peer12_disconnect = false;
    bool unexpected_connect_failure = false;
    std::uint64_t last_reconnect_attempts = 0;
    std::uint64_t last_successful_reauthentications = 0;
    bool peer10_accounting_exact = false;
    bool peer12_health_clean = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(28);

    while (std::chrono::steady_clock::now() < deadline) {
        for (const auto& event : service.drain_events(64)) {
            if (event.kind == ControlPlaneServiceEventKind::PeerConnectFailed) {
                unexpected_connect_failure = true;
                std::cerr << "repeated reconnect unexpected connect failure for ServerID "
                          << event.server.value << ": " << event.message << '\n';
            } else if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated) {
                if (event.session == 0 ||
                    !service.authenticated_peer(event.session).has_value()) {
                    service.stop();
                    return 65;
                }
                if (event.server == ServerID{10}) {
                    if (std::find(peer10_sessions.begin(), peer10_sessions.end(),
                                  event.session) == peer10_sessions.end())
                        peer10_sessions.push_back(event.session);
                } else if (event.server == ServerID{12}) {
                    if (stable_peer12_session != 0 &&
                        stable_peer12_session != event.session) {
                        service.stop();
                        return 66;
                    }
                    stable_peer12_session = event.session;
                } else {
                    service.stop();
                    return 67;
                }
            } else if (event.kind == ControlPlaneServiceEventKind::PeerDisconnected) {
                if (event.server == ServerID{10}) {
                    if (std::find(peer10_disconnected.begin(), peer10_disconnected.end(),
                                  event.session) == peer10_disconnected.end())
                        peer10_disconnected.push_back(event.session);
                } else if (event.server == ServerID{12}) {
                    unexpected_peer12_disconnect = true;
                }
            } else if (event.kind == ControlPlaneServiceEventKind::FrameReceived &&
                       event.frame.kind == ServerControlFrameKind::Status &&
                       event.frame.payload ==
                           std::vector<std::uint8_t>{0x50, 0x4f, 0x4e, 0x47}) {
                if (event.server == ServerID{10}) {
                    ++peer10_pongs;
                    if (!peer10_sessions.empty() &&
                        event.session == peer10_sessions.back())
                        final_peer10_pong_session = event.session;
                } else if (event.server == ServerID{12}) {
                    ++stable_peer12_pongs;
                }
            }
        }

        for (const auto session : peer10_sessions) {
            if (std::find(pinged_sessions.begin(), pinged_sessions.end(), session) ==
                pinged_sessions.end()) {
                if (!service.queue(session, {
                        ServerControlFrameKind::Status, {0x50, 0x49, 0x4e, 0x47}})) {
                    service.stop();
                    return 68;
                }
                pinged_sessions.push_back(session);
            }
        }
        if (stable_peer12_session != 0 && !stable_peer12_ping_sent) {
            stable_peer12_ping_sent = service.queue(stable_peer12_session, {
                ServerControlFrameKind::Status, {0x50, 0x49, 0x4e, 0x47}});
            if (!stable_peer12_ping_sent) {
                service.stop();
                return 69;
            }
        }

        const auto service_health = service.health();
        const auto peer_health = service.peer_health();
        const auto peer10 = std::find_if(peer_health.begin(), peer_health.end(),
            [](const ControlPlanePeerHealth& value) { return value.server == ServerID{10}; });
        const auto peer12 = std::find_if(peer_health.begin(), peer_health.end(),
            [](const ControlPlanePeerHealth& value) { return value.server == ServerID{12}; });
        last_reconnect_attempts = service_health.reconnect_attempts;
        last_successful_reauthentications = service_health.successful_reauthentications;
        peer10_accounting_exact = peer10 != peer_health.end() &&
            peer10->disconnect_count == expected_reconnects &&
            peer10->connect_failure_count == 0 &&
            peer10->last_failure == ControlPlanePeerFailureKind::TransportClosed &&
            last_reconnect_attempts == expected_reconnects &&
            last_successful_reauthentications == expected_reconnects;
        peer12_health_clean = peer12 != peer_health.end() &&
            peer12->state == ControlPlanePeerState::Connected &&
            peer12->session == stable_peer12_session &&
            peer12->disconnect_count == 0 &&
            peer12->connect_failure_count == 0;

        const bool old_sessions_retired = peer10_sessions.size() == expected_reconnects + 1 &&
            peer10_disconnected.size() == expected_reconnects &&
            std::all_of(peer10_sessions.begin(), peer10_sessions.end() - 1,
                [&](dwe::core::SessionId session) {
                    return std::find(peer10_disconnected.begin(), peer10_disconnected.end(),
                                     session) != peer10_disconnected.end() &&
                           !service.authenticated_peer(session).has_value();
                });
        const bool complete = !unexpected_connect_failure &&
            !unexpected_peer12_disconnect && old_sessions_retired &&
            pinged_sessions.size() == expected_reconnects + 1 &&
            stable_peer12_session != 0 && stable_peer12_ping_sent &&
            stable_peer12_pongs >= 1 && !peer10_sessions.empty() &&
            final_peer10_pong_session == peer10_sessions.back() &&
            peer10_accounting_exact &&
            peer12_health_clean &&
            service_health.desired_peers == 2 &&
            service_health.active_desired_peers == 2 &&
            service.authenticated_peer(peer10_sessions.back()).has_value();
        if (complete) {
            service.stop();
            return registry.size() == 0 ? 0 : 70;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::cerr << "repeated reconnect diagnostics: peer10_sessions="
              << peer10_sessions.size()
              << " peer10_disconnected=" << peer10_disconnected.size()
              << " pinged=" << pinged_sessions.size()
              << " reconnect_attempts=" << last_reconnect_attempts
              << " successful_reauthentications=" << last_successful_reauthentications
              << " exact_accounting=" << peer10_accounting_exact
              << " stable_peer12_clean=" << peer12_health_clean
              << " peer12_disconnect=" << unexpected_peer12_disconnect
              << " connect_failure=" << unexpected_connect_failure
              << " peer10_pongs=" << peer10_pongs
              << " final_peer10_pong=" << (!peer10_sessions.empty() &&
                    final_peer10_pong_session == peer10_sessions.back())
              << " peer12_pongs=" << stable_peer12_pongs
              << " peer10_session_ids=";
    for (const auto session : peer10_sessions) std::cerr << session << ',';
    std::cerr << " pinged_session_ids=";
    for (const auto session : pinged_sessions) std::cerr << session << ',';
    std::cerr << " disconnected_session_ids=";
    for (const auto session : peer10_disconnected) std::cerr << session << ',';
    std::cerr << '\n';
    service.stop();
    return 71;
}

int run_client(const char* ca, const char* cert, const char* key,
                const char* port_file, bool rotate_client_context = false) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    std::uint16_t port = 0;
    while (std::chrono::steady_clock::now() < deadline) {
        std::ifstream input(port_file);
        unsigned value = 0;
        if (input >> value && value > 0 && value <= 65535) {
            port = static_cast<std::uint16_t>(value);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!port) return 20;

    const auto configure_client = [&](SSL_CTX* context) {
        OpenSslMtlsConfig config;
        config.certificate_chain_file = cert;
        config.private_key_file = key;
        config.trust_bundle_file = ca;
        std::string error;
        return OpenSslMtlsPeerRegistry::configure_client_context(context, config, &error);
    };

    SSL_CTX* context = SSL_CTX_new(TLS_client_method());
    if (!context) return 21;
    if (!configure_client(context)) {
        SSL_CTX_free(context);
        return 22;
    }

    OpenSslMtlsPeerRegistry registry(4);
    const MtlsServerIdentityMap identities{{"spiffe://dwe/server/10", ServerID{10}}};
    auto manager = std::make_unique<OpenSslMtlsControlPlane>(
        nullptr, context, registry, identities, test_limits());
    SSL_CTX_free(context);

    ControlPlaneServiceLimits service_limits;
    service_limits.poll_interval = std::chrono::milliseconds(1);
    service_limits.tls_rotation_grace_period = std::chrono::milliseconds(10);
    ControlPlaneService service(std::move(manager), service_limits, test_limits());
    if (!service.start()) return 23;
    if (!service.connect_peer("127.0.0.1", port, ServerID{10}, "localhost")) {
        service.stop();
        return 24;
    }

    dwe::core::SessionId first_session = 0;
    dwe::core::SessionId replacement_session = 0;
    bool first_authenticated = false;
    bool replacement_authenticated = false;
    bool first_ping_sent = false;
    bool replacement_ping_sent = false;
    bool client_rotation_requested = false;
    bool client_rotation_completed = false;
    bool retirement_started = false;
    std::size_t retirement_started_count = 0;
    bool retirement_preceded_reauthentication = true;
    std::size_t pong_count = 0;
    const auto stop = std::chrono::steady_clock::now() + std::chrono::seconds(22);
    while (std::chrono::steady_clock::now() < stop &&
           (!replacement_authenticated || pong_count < 2)) {
        for (const auto& event : service.drain_events(32)) {
            if (event.kind == ControlPlaneServiceEventKind::PeerConnectFailed) {
                service.stop();
                return 25;
            }
            if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated) {
                if (event.server != ServerID{10}) {
                    service.stop();
                    return 26;
                }
                if (!first_authenticated) {
                    first_session = event.session;
                    first_authenticated = first_session != 0 &&
                        service.authenticated_peer(first_session).has_value();
                } else if (event.session != first_session) {
                    if (rotate_client_context && !retirement_started)
                        retirement_preceded_reauthentication = false;
                    replacement_session = event.session;
                    replacement_authenticated = replacement_session != 0 &&
                        service.authenticated_peer(replacement_session).has_value();
                }
            }
            if (event.kind == ControlPlaneServiceEventKind::PeerRetirementStarted &&
                event.server == ServerID{10} && event.session == first_session) {
                retirement_started = true;
                ++retirement_started_count;
            }
            if (event.kind == ControlPlaneServiceEventKind::TlsContextsRotated &&
                event.message.find("1 authenticated outbound session(s)") !=
                    std::string::npos)
                client_rotation_completed = true;
            if (event.kind == ControlPlaneServiceEventKind::FrameReceived &&
                event.frame.kind == ServerControlFrameKind::Status &&
                event.frame.payload == std::vector<std::uint8_t>{0x50, 0x4f, 0x4e, 0x47})
                ++pong_count;

        }

        if (first_authenticated && !first_ping_sent) {
            first_ping_sent = service.queue(first_session, {
                ServerControlFrameKind::Status, {0x50, 0x49, 0x4e, 0x47}});
            if (!first_ping_sent) {
                service.stop();
                return 27;
            }
        }

        if (rotate_client_context && first_authenticated && first_ping_sent &&
            pong_count >= 1 && !client_rotation_requested) {
            SSL_CTX* replacement = SSL_CTX_new(TLS_client_method());
            if (!replacement || !configure_client(replacement)) {
                SSL_CTX_free(replacement);
                service.stop();
                return 32;
            }
            client_rotation_requested =
                service.rotate_tls_contexts(nullptr, replacement);
            SSL_CTX_free(replacement);
            if (!client_rotation_requested) {
                service.stop();
                return 33;
            }
        }

        if (replacement_authenticated && !replacement_ping_sent) {
            replacement_ping_sent = service.queue(replacement_session, {
                ServerControlFrameKind::Status, {0x50, 0x49, 0x4e, 0x47}});
            if (!replacement_ping_sent) {
                service.stop();
                return 30;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const bool success = first_authenticated && first_ping_sent &&
        pong_count >= 2 && replacement_authenticated &&
        replacement_session != first_session && replacement_ping_sent &&
        (!rotate_client_context ||
         (client_rotation_requested && client_rotation_completed &&
          retirement_started_count == 1 && retirement_preceded_reauthentication));
    if (!success) {
        std::cerr << "client rotation diagnostics: first_authenticated=" << first_authenticated
                  << " first_ping_sent=" << first_ping_sent
                  << " pong_count=" << pong_count
                  << " replacement_authenticated=" << replacement_authenticated
                  << " same_session=" << (replacement_session == first_session)
                  << " replacement_ping_sent=" << replacement_ping_sent
                  << " client_rotation_requested=" << client_rotation_requested
                  << " client_rotation_completed=" << client_rotation_completed
                  << " retirement_started=" << retirement_started
                  << " retirement_started_count=" << retirement_started_count
                  << " retirement_preceded_reauthentication="
                  << retirement_preceded_reauthentication << '\n';
    }
    service.stop();
    return success ? 0 : 31;
}

#if defined(_WIN32)
struct ChildProcess {
    HANDLE process = nullptr;
    bool valid() const { return process != nullptr; }
};
using ProcessExitCode = DWORD;

std::wstring widen_argument(const std::string& value) {
    if (value.empty()) return {};
    const int count = MultiByteToWideChar(CP_ACP, 0, value.data(),
        static_cast<int>(value.size()), nullptr, 0);
    if (count <= 0) return {};
    std::wstring result(static_cast<std::size_t>(count), L'\0');
    if (MultiByteToWideChar(CP_ACP, 0, value.data(),
            static_cast<int>(value.size()), result.data(), count) != count)
        return {};
    return result;
}

std::wstring quote_windows_argument(const std::wstring& value) {
    std::wstring quoted = L"\"";
    std::size_t backslashes = 0;
    for (const wchar_t ch : value) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'\"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'\"');
            backslashes = 0;
        } else {
            quoted.append(backslashes, L'\\');
            backslashes = 0;
            quoted.push_back(ch);
        }
    }
    quoted.append(backslashes * 2, L'\\');
    quoted.push_back(L'\"');
    return quoted;
}

ChildProcess spawn(const std::filesystem::path& executable,
                   const std::vector<std::string>& arguments) {
    const std::wstring executable_w = executable.wstring();
    std::wstring command = quote_windows_argument(executable_w);
    for (const auto& argument : arguments) {
        const std::wstring wide = widen_argument(argument);
        if (wide.empty() && !argument.empty()) return {};
        command.push_back(L' ');
        command += quote_windows_argument(wide);
    }

    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable_w.c_str(), mutable_command.data(),
            nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
            &startup, &process))
        return {};
    CloseHandle(process.hThread);
    return {process.hProcess};
}

bool wait_for_process(ChildProcess& child, std::chrono::milliseconds timeout,
                      ProcessExitCode& status) {
    if (!child.valid()) return false;
    const auto bounded = static_cast<DWORD>(
        std::min<std::int64_t>(timeout.count(), MAXDWORD - 1));
    const DWORD result = WaitForSingleObject(child.process, bounded);
    if (result == WAIT_OBJECT_0) {
        const bool read_status = GetExitCodeProcess(child.process, &status) != FALSE;
        CloseHandle(child.process);
        child.process = nullptr;
        return read_status;
    }
    if (result == WAIT_TIMEOUT) {
        TerminateProcess(child.process, 1);
        WaitForSingleObject(child.process, INFINITE);
        GetExitCodeProcess(child.process, &status);
        CloseHandle(child.process);
        child.process = nullptr;
        return false;
    }
    TerminateProcess(child.process, 1);
    WaitForSingleObject(child.process, INFINITE);
    CloseHandle(child.process);
    child.process = nullptr;
    return false;
}

bool process_succeeded(ProcessExitCode status) { return status == 0; }
#else
struct ChildProcess {
    pid_t pid = -1;
    bool valid() const { return pid > 0; }
};
using ProcessExitCode = int;

ChildProcess spawn(const std::filesystem::path& executable,
                   const std::vector<std::string>& arguments) {
    const pid_t pid = fork();
    if (pid != 0) return {pid};

    std::vector<char*> child_argv;
    child_argv.reserve(arguments.size() + 2);
    child_argv.push_back(const_cast<char*>(executable.c_str()));
    for (const auto& argument : arguments)
        child_argv.push_back(const_cast<char*>(argument.c_str()));
    child_argv.push_back(nullptr);
    execv(executable.c_str(), child_argv.data());
    _exit(127);
}

bool wait_for_process(ChildProcess& child, std::chrono::milliseconds timeout,
                      ProcessExitCode& status) {
    if (!child.valid()) return false;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const pid_t result = waitpid(child.pid, &status, WNOHANG);
        if (result == child.pid) { child.pid = -1; return true; }
        if (result < 0) {
            if (errno == EINTR) continue;
            child.pid = -1;
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // Never leave a hung child or zombie behind when the integration test times out.
    if (kill(child.pid, SIGTERM) != 0 && errno != ESRCH) return false;
    const auto terminate_deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < terminate_deadline) {
        const pid_t result = waitpid(child.pid, &status, WNOHANG);
        if (result == child.pid) { child.pid = -1; return false; }
        if (result < 0) {
            if (errno == EINTR) continue;
            child.pid = -1;
            return errno == ECHILD;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (kill(child.pid, SIGKILL) != 0 && errno != ESRCH) return false;
    while (true) {
        const pid_t result = waitpid(child.pid, &status, 0);
        if (result == child.pid) { child.pid = -1; return false; }
        if (result < 0 && errno == EINTR) continue;
        child.pid = -1;
        return result < 0 && errno == ECHILD;
    }
}

bool process_succeeded(ProcessExitCode status) {
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
#endif
} // namespace

int main(int argc, char** argv) {
    if (argc == 6 && std::string(argv[1]) == "--server")
        return run_server(argv[2], argv[3], argv[4], argv[5]);
    if (argc == 6 && std::string(argv[1]) == "--server-single")
        return run_server(argv[2], argv[3], argv[4], argv[5], false, 1);
    if (argc == 6 && std::string(argv[1]) == "--server-abort")
        return run_server(argv[2], argv[3], argv[4], argv[5], false, 1, true, true);
    if (argc == 6 && std::string(argv[1]) == "--server-abort-repeated")
        return run_server(argv[2], argv[3], argv[4], argv[5], false, 1, true, true, 2);
    if (argc == 6 && std::string(argv[1]) == "--server-stable")
        return run_server(argv[2], argv[3], argv[4], argv[5], false, 1, false);
    if (argc == 7 && std::string(argv[1]) == "--client-multi")
        return run_client_multi_peer(argv[2], argv[3], argv[4], argv[5], argv[6], false);
    if (argc == 7 && std::string(argv[1]) == "--client-multi-reconnect")
        return run_client_multi_peer(argv[2], argv[3], argv[4], argv[5], argv[6], true);
    if (argc == 7 && std::string(argv[1]) == "--client-multi-reconnect-repeated")
        return run_client_multi_peer_repeated(argv[2], argv[3], argv[4], argv[5], argv[6], 2);
    if (argc == 6 && std::string(argv[1]) == "--server-outbound")
        return run_server(argv[2], argv[3], argv[4], argv[5], false);
    if (argc == 6 && std::string(argv[1]) == "--client")
        return run_client(argv[2], argv[3], argv[4], argv[5]);
    if (argc == 6 && std::string(argv[1]) == "--client-outbound")
        return run_client(argv[2], argv[3], argv[4], argv[5], true);

    int failures = 0;
    const auto check = [&](bool ok, const char* message) {
        if (!ok) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
    };

    const auto suffix = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto temp = std::filesystem::temp_directory_path();
    const auto ca_path = temp / ("dwe-process-ca-" + suffix + ".pem");
    const auto server_cert = temp / ("dwe-process-server-" + suffix + ".pem");
    const auto server_key = temp / ("dwe-process-server-key-" + suffix + ".pem");
    const auto client_cert = temp / ("dwe-process-client-" + suffix + ".pem");
    const auto client_key = temp / ("dwe-process-client-key-" + suffix + ".pem");
    const auto second_client_cert = temp / ("dwe-process-client-2-" + suffix + ".pem");
    const auto second_client_key = temp / ("dwe-process-client-2-key-" + suffix + ".pem");
    const auto port_file = temp / ("dwe-process-port-" + suffix + ".txt");

    EVP_PKEY* ca_key = make_key();
    EVP_PKEY* server_key_value = make_key();
    EVP_PKEY* client_key_value = make_key();
    EVP_PKEY* second_client_key_value = make_key();
    X509* ca = ca_key ? make_certificate(ca_key, nullptr, nullptr, 1, "DWE Test CA", "", true) : nullptr;
    X509* server = server_key_value && ca && ca_key
        ? make_certificate(server_key_value, ca, ca_key, 2, "DWE Server 10",
                           "spiffe://dwe/server/10", false) : nullptr;
    X509* client = client_key_value && ca && ca_key
        ? make_certificate(client_key_value, ca, ca_key, 3, "DWE Server 11",
                           "spiffe://dwe/server/11", false) : nullptr;
    X509* second_client = second_client_key_value && ca && ca_key
        ? make_certificate(second_client_key_value, ca, ca_key, 4, "DWE Server 12",
                           "spiffe://dwe/server/12", false) : nullptr;
    const bool files_ok = ca && server && client && second_client &&
        write_pem(ca_path, ca) && write_pem(server_cert, server) &&
        write_key(server_key, server_key_value) &&
        write_pem(client_cert, client) && write_key(client_key, client_key_value) &&
        write_pem(second_client_cert, second_client) &&
        write_key(second_client_key, second_client_key_value);
    check(files_ok, "generate a test CA and three distinct server identities");
    EVP_PKEY_free(ca_key);
    EVP_PKEY_free(server_key_value);
    EVP_PKEY_free(client_key_value);
    EVP_PKEY_free(second_client_key_value);
    X509_free(ca);
    X509_free(server);
    X509_free(client);
    X509_free(second_client);

    std::error_code ignored;
    const auto outbound_port_file =
        temp / ("dwe-process-outbound-port-" + suffix + ".txt");
    if (files_ok) {
        const auto executable = std::filesystem::absolute(argv[0]);
        ChildProcess server_process = spawn(executable, {
            "--server", ca_path.string(), server_cert.string(), server_key.string(),
            port_file.string()});
        check(server_process.valid(), "spawn independent target server process");
        if (server_process.valid()) {
            ChildProcess first_client_process = spawn(executable, {
                "--client", ca_path.string(), client_cert.string(), client_key.string(),
                port_file.string()});
            ChildProcess second_client_process = spawn(executable, {
                "--client", ca_path.string(), second_client_cert.string(),
                second_client_key.string(), port_file.string()});
            check(first_client_process.valid(),
                  "spawn first independent requesting server process");
            check(second_client_process.valid(),
                  "spawn second independent requesting server process");

            ProcessExitCode first_client_status = 0;
            ProcessExitCode second_client_status = 0;
            ProcessExitCode server_status = 0;
            const bool first_spawned = first_client_process.valid();
            const bool second_spawned = second_client_process.valid();
            const bool first_finished = first_spawned &&
                wait_for_process(first_client_process, std::chrono::seconds(25),
                                 first_client_status);
            const bool second_finished = second_spawned &&
                wait_for_process(second_client_process, std::chrono::seconds(25),
                                 second_client_status);
            if (first_spawned)
                check(first_finished && process_succeeded(first_client_status),
                      "first requesting process reauthenticates after server TLS rotation");
            if (second_spawned)
                check(second_finished && process_succeeded(second_client_status),
                      "second requesting process reauthenticates after server TLS rotation");

            const bool server_finished = wait_for_process(
                server_process, std::chrono::seconds(25), server_status);
            check(server_finished && process_succeeded(server_status),
                  "target process retires both exact inbound sessions and cleans up");
        }

        ChildProcess outbound_server_process = spawn(executable, {
            "--server-outbound", ca_path.string(), server_cert.string(),
            server_key.string(), outbound_port_file.string()});
        check(outbound_server_process.valid(),
              "spawn target process for concurrent outbound client TLS rotation");
        if (outbound_server_process.valid()) {
            ChildProcess first_outbound_client = spawn(executable, {
                "--client-outbound", ca_path.string(), client_cert.string(),
                client_key.string(), outbound_port_file.string()});
            ChildProcess second_outbound_client = spawn(executable, {
                "--client-outbound", ca_path.string(), second_client_cert.string(),
                second_client_key.string(), outbound_port_file.string()});
            check(first_outbound_client.valid(),
                  "spawn first outbound client-context rotation process");
            check(second_outbound_client.valid(),
                  "spawn second outbound client-context rotation process");

            ProcessExitCode first_outbound_status = 0;
            ProcessExitCode second_outbound_status = 0;
            ProcessExitCode outbound_server_status = 0;
            const bool first_outbound_spawned = first_outbound_client.valid();
            const bool second_outbound_spawned = second_outbound_client.valid();
            const bool first_outbound_finished = first_outbound_spawned &&
                wait_for_process(first_outbound_client, std::chrono::seconds(25),
                                 first_outbound_status);
            const bool second_outbound_finished = second_outbound_spawned &&
                wait_for_process(second_outbound_client, std::chrono::seconds(25),
                                 second_outbound_status);
            if (first_outbound_spawned)
                check(first_outbound_finished &&
                      process_succeeded(first_outbound_status),
                      "first outbound peer rotates its client TLS context and reauthenticates");
            if (second_outbound_spawned)
                check(second_outbound_finished &&
                      process_succeeded(second_outbound_status),
                      "second outbound peer rotates its client TLS context and reauthenticates");

            const bool outbound_server_finished = wait_for_process(
                outbound_server_process, std::chrono::seconds(40),
                outbound_server_status);
            if (!outbound_server_finished ||
                !process_succeeded(outbound_server_status)) {
                std::cerr << "outbound rotation target diagnostics: finished="
                          << outbound_server_finished
                          << " exit_code=" << outbound_server_status << '\n';
            }
            check(outbound_server_finished &&
                  process_succeeded(outbound_server_status),
                  "target observes both outbound peers reconnect and exchange application frames");
        }
        std::filesystem::remove(outbound_port_file, ignored);
        const auto first_peer_port_file =
            temp / ("dwe-process-peer-10-port-" + suffix + ".txt");
        const auto second_peer_port_file =
            temp / ("dwe-process-peer-12-port-" + suffix + ".txt");
        ChildProcess first_peer_server = spawn(executable, {
            "--server-single", ca_path.string(), server_cert.string(),
            server_key.string(), first_peer_port_file.string()});
        ChildProcess second_peer_server = spawn(executable, {
            "--server-single", ca_path.string(), second_client_cert.string(),
            second_client_key.string(), second_peer_port_file.string()});
        check(first_peer_server.valid(),
              "spawn first distinct outbound target server identity");
        check(second_peer_server.valid(),
              "spawn second distinct outbound target server identity");
        if (first_peer_server.valid() && second_peer_server.valid()) {
            ChildProcess multi_peer_client = spawn(executable, {
                "--client-multi", ca_path.string(), client_cert.string(),
                client_key.string(), first_peer_port_file.string(),
                second_peer_port_file.string()});
            check(multi_peer_client.valid(),
                  "spawn one client process managing two desired outbound peers");
            ProcessExitCode client_status = 0;
            ProcessExitCode first_server_status = 0;
            ProcessExitCode second_server_status = 0;
            const bool client_finished = multi_peer_client.valid() &&
                wait_for_process(multi_peer_client, std::chrono::seconds(30), client_status);
            const bool client_succeeded = client_finished &&
                process_succeeded(client_status);
            if (multi_peer_client.valid())
                check(client_succeeded,
                      "one ControlPlaneService rotates one client TLS context across both desired peers");
            if (client_succeeded) {
                const bool first_server_finished = wait_for_process(
                    first_peer_server, std::chrono::seconds(30), first_server_status);
                const bool second_server_finished = wait_for_process(
                    second_peer_server, std::chrono::seconds(30), second_server_status);
                check(first_server_finished && process_succeeded(first_server_status),
                      "first target observes old and replacement sessions and cleans up");
                check(second_server_finished && process_succeeded(second_server_status),
                      "second target observes old and replacement sessions and cleans up");
            } else {
                ProcessExitCode unused_status = 0;
                if (first_peer_server.valid())
                    wait_for_process(first_peer_server, std::chrono::milliseconds(100),
                                     unused_status);
                if (second_peer_server.valid())
                    wait_for_process(second_peer_server, std::chrono::milliseconds(100),
                                     unused_status);
            }
        } else {
            ProcessExitCode unused_status = 0;
            if (first_peer_server.valid())
                wait_for_process(first_peer_server, std::chrono::milliseconds(100),
                                 unused_status);
            if (second_peer_server.valid())
                wait_for_process(second_peer_server, std::chrono::milliseconds(100),
                                 unused_status);
        }
        std::filesystem::remove(first_peer_port_file, ignored);
        std::filesystem::remove(second_peer_port_file, ignored);

        const auto reconnect_first_port_file =
            temp / ("dwe-process-peer-10-reconnect-port-" + suffix + ".txt");
        const auto reconnect_second_port_file =
            temp / ("dwe-process-peer-12-reconnect-port-" + suffix + ".txt");
        ChildProcess reconnect_first_server = spawn(executable, {
            "--server-abort", ca_path.string(), server_cert.string(),
            server_key.string(), reconnect_first_port_file.string()});
        ChildProcess stable_second_server = spawn(executable, {
            "--server-stable", ca_path.string(), second_client_cert.string(),
            second_client_key.string(), reconnect_second_port_file.string()});
        check(reconnect_first_server.valid(),
              "spawn reconnect target for ServerID 10");
        check(stable_second_server.valid(),
              "spawn stable target for ServerID 12");
        if (reconnect_first_server.valid() && stable_second_server.valid()) {
            ChildProcess reconnect_client = spawn(executable, {
                "--client-multi-reconnect", ca_path.string(), client_cert.string(),
                client_key.string(), reconnect_first_port_file.string(),
                reconnect_second_port_file.string()});
            check(reconnect_client.valid(),
                  "spawn one service to reconnect one of two desired peers");
            ProcessExitCode client_status = 0;
            ProcessExitCode first_server_status = 0;
            ProcessExitCode second_server_status = 0;
            const bool client_finished = reconnect_client.valid() &&
                wait_for_process(reconnect_client, std::chrono::seconds(30), client_status);
            const bool client_succeeded = client_finished &&
                process_succeeded(client_status);
            if (reconnect_client.valid())
                check(client_succeeded,
                      "ServerID 10 reconnects while ServerID 12 keeps its original session");
            if (client_succeeded) {
                const bool first_server_finished = wait_for_process(
                    reconnect_first_server, std::chrono::seconds(30), first_server_status);
                const bool second_server_finished = wait_for_process(
                    stable_second_server, std::chrono::seconds(30), second_server_status);
                check(first_server_finished && process_succeeded(first_server_status),
                      "ServerID 10 target observes old and replacement sessions");
                check(second_server_finished && process_succeeded(second_server_status),
                      "ServerID 12 target observes only its stable original session");
            } else {
                ProcessExitCode unused_status = 0;
                if (reconnect_first_server.valid())
                    wait_for_process(reconnect_first_server, std::chrono::milliseconds(100),
                                     unused_status);
                if (stable_second_server.valid())
                    wait_for_process(stable_second_server, std::chrono::milliseconds(100),
                                     unused_status);
            }
        } else {
            ProcessExitCode unused_status = 0;
            if (reconnect_first_server.valid())
                wait_for_process(reconnect_first_server, std::chrono::milliseconds(100),
                                 unused_status);
            if (stable_second_server.valid())
                wait_for_process(stable_second_server, std::chrono::milliseconds(100),
                                 unused_status);
        }
        std::filesystem::remove(reconnect_first_port_file, ignored);
        std::filesystem::remove(reconnect_second_port_file, ignored);

        const auto repeated_first_port_file =
            temp / ("dwe-process-peer-10-repeated-port-" + suffix + ".txt");
        const auto repeated_second_port_file =
            temp / ("dwe-process-peer-12-repeated-port-" + suffix + ".txt");
        ChildProcess repeated_first_server = spawn(executable, {
            "--server-abort-repeated", ca_path.string(), server_cert.string(),
            server_key.string(), repeated_first_port_file.string()});
        ChildProcess repeated_stable_server = spawn(executable, {
            "--server-stable", ca_path.string(), second_client_cert.string(),
            second_client_key.string(), repeated_second_port_file.string()});
        check(repeated_first_server.valid(),
              "spawn peer 10 target that aborts two successive inbound sessions");
        check(repeated_stable_server.valid(),
              "spawn independent stable peer 12 target for repeated reconnect test");
        if (repeated_first_server.valid() && repeated_stable_server.valid()) {
            ChildProcess repeated_client = spawn(executable, {
                "--client-multi-reconnect-repeated", ca_path.string(), client_cert.string(),
                client_key.string(), repeated_first_port_file.string(),
                repeated_second_port_file.string()});
            check(repeated_client.valid(),
                  "spawn client service for repeated reconnect of only peer 10");
            ProcessExitCode repeated_client_status = 0;
            ProcessExitCode repeated_first_status = 0;
            ProcessExitCode repeated_stable_status = 0;
            const bool repeated_client_finished = repeated_client.valid() &&
                wait_for_process(repeated_client, std::chrono::seconds(35),
                                 repeated_client_status);
            const bool repeated_client_succeeded = repeated_client_finished &&
                process_succeeded(repeated_client_status);
            if (repeated_client.valid())
                check(repeated_client_succeeded,
                      "peer 10 survives two transport losses while peer 12 remains on its original session");
            if (repeated_client_succeeded) {
                const bool repeated_first_finished = wait_for_process(
                    repeated_first_server, std::chrono::seconds(45), repeated_first_status);
                const bool repeated_stable_finished = wait_for_process(
                    repeated_stable_server, std::chrono::seconds(30), repeated_stable_status);
                if (!repeated_first_finished || !process_succeeded(repeated_first_status)) {
                    std::cerr << "repeated reconnect peer-10 target exit diagnostics: finished="
                              << repeated_first_finished
                              << " exit_code=" << repeated_first_status << '\n';
                }
                if (!repeated_stable_finished || !process_succeeded(repeated_stable_status)) {
                    std::cerr << "repeated reconnect peer-12 target exit diagnostics: finished="
                              << repeated_stable_finished
                              << " exit_code=" << repeated_stable_status << '\n';
                }
                if (!repeated_first_finished || !process_succeeded(repeated_first_status)) {
                    std::ifstream diagnostic_file(repeated_first_port_file.string() +
                                                   ".diagnostics");
                    if (diagnostic_file) {
                        std::cerr << "repeated reconnect peer-10 target details: "
                                  << diagnostic_file.rdbuf();
                    } else {
                        std::cerr << "repeated reconnect peer-10 target produced no diagnostic file\\n";
                    }
                }
                check(repeated_first_finished && process_succeeded(repeated_first_status),
                      "peer 10 target observes three distinct sessions and two exact aborts");
                check(repeated_stable_finished && process_succeeded(repeated_stable_status),
                      "peer 12 target observes only its stable original session");
            } else {
                ProcessExitCode unused_status = 0;
                if (repeated_first_server.valid())
                    wait_for_process(repeated_first_server, std::chrono::milliseconds(100),
                                     unused_status);
                if (repeated_stable_server.valid())
                    wait_for_process(repeated_stable_server, std::chrono::milliseconds(100),
                                     unused_status);
            }
        } else {
            ProcessExitCode unused_status = 0;
            if (repeated_first_server.valid())
                wait_for_process(repeated_first_server, std::chrono::milliseconds(100),
                                 unused_status);
            if (repeated_stable_server.valid())
                wait_for_process(repeated_stable_server, std::chrono::milliseconds(100),
                                 unused_status);
        }
        std::filesystem::remove(repeated_first_port_file, ignored);
        std::filesystem::remove(repeated_first_port_file.string() + ".diagnostics", ignored);
        std::filesystem::remove(repeated_second_port_file, ignored);
        std::filesystem::remove(repeated_second_port_file.string() + ".diagnostics", ignored);
    }
    std::filesystem::remove(ca_path, ignored);
    std::filesystem::remove(server_cert, ignored);
    std::filesystem::remove(server_key, ignored);
    std::filesystem::remove(client_cert, ignored);
    std::filesystem::remove(client_key, ignored);
    std::filesystem::remove(second_client_cert, ignored);
    std::filesystem::remove(second_client_key, ignored);
    std::filesystem::remove(port_file, ignored);

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "OpenSSL mTLS rotation and isolated desired-peer reconnect: PASS\n";
    return failures ? 1 : 0;
}
