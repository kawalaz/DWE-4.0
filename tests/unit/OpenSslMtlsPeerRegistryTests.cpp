#include "dwe/world/OpenSslMtlsPeerRegistry.h"
#include "dwe/world/OpenSslMtlsConnection.h"
#include "dwe/world/OpenSslMtlsControlChannel.h"
#include "dwe/world/OpenSslMtlsControlPlane.h"
#include "dwe/world/ControlPlaneService.h"
#include "dwe/world/ServerControlFrame.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include <openssl/ec.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>

using namespace dwe::world;


namespace {

EVP_PKEY* make_ec_key() {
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

bool add_cert_extension(X509* certificate, X509* issuer, int nid, const char* value) {
    X509V3_CTX context{};
    X509V3_set_ctx(&context, issuer, certificate, nullptr, nullptr, 0);
    X509_EXTENSION* extension = X509V3_EXT_conf_nid(
        nullptr, &context, nid, const_cast<char*>(value));
    if (!extension) return false;
    const bool ok = X509_add_ext(certificate, extension, -1) == 1;
    X509_EXTENSION_free(extension);
    return ok;
}

X509* make_ca_certificate(EVP_PKEY* key) {
    X509* certificate = X509_new();
    if (!certificate) return nullptr;
    X509_set_version(certificate, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1);
    X509_gmtime_adj(X509_getm_notBefore(certificate), -60);
    X509_gmtime_adj(X509_getm_notAfter(certificate), 86400);
    X509_set_pubkey(certificate, key);
    X509_NAME* subject = X509_get_subject_name(certificate);
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>("DWE test CA"), -1, -1, 0);
    X509_set_issuer_name(certificate, subject);
    const bool ok = add_cert_extension(certificate, certificate, NID_basic_constraints, "critical,CA:TRUE") &&
                    add_cert_extension(certificate, certificate, NID_key_usage, "critical,keyCertSign,cRLSign") &&
                    X509_sign(certificate, key, EVP_sha256()) > 0;
    if (!ok) { X509_free(certificate); return nullptr; }
    return certificate;
}

X509_CRL* make_revocation_list(X509* ca, EVP_PKEY* ca_key, X509* revoked_certificate) {
    X509_CRL* crl = X509_CRL_new();
    X509_REVOKED* revoked = X509_REVOKED_new();
    ASN1_TIME* last_update = ASN1_TIME_new();
    ASN1_TIME* next_update = ASN1_TIME_new();
    ASN1_TIME* revoked_at = ASN1_TIME_new();
    const bool prepared = crl && revoked && last_update && next_update && revoked_at &&
        X509_CRL_set_version(crl, 1) == 1 &&
        X509_CRL_set_issuer_name(crl, X509_get_subject_name(ca)) == 1 &&
        X509_gmtime_adj(last_update, -60) != nullptr &&
        X509_gmtime_adj(next_update, 3600) != nullptr &&
        X509_CRL_set1_lastUpdate(crl, last_update) == 1 &&
        X509_CRL_set1_nextUpdate(crl, next_update) == 1;
    ASN1_TIME_free(last_update);
    ASN1_TIME_free(next_update);
    // The revoked entry owns a copy of the certificate serial and an explicit
    // revocation timestamp; the CRL is signed by the issuing CA.
    ASN1_INTEGER* serial = revoked_certificate
        ? ASN1_INTEGER_dup(X509_get_serialNumber(revoked_certificate)) : nullptr;
    const bool entry_ok = prepared && serial &&
        X509_REVOKED_set_serialNumber(revoked, serial) == 1 &&
        X509_gmtime_adj(revoked_at, -30) != nullptr &&
        X509_REVOKED_set_revocationDate(revoked, revoked_at) == 1;
    ASN1_INTEGER_free(serial);
    ASN1_TIME_free(revoked_at);
    if (!entry_ok || X509_CRL_add0_revoked(crl, revoked) != 1) {
        X509_REVOKED_free(revoked);
        X509_CRL_free(crl);
        return nullptr;
    }
    revoked = nullptr;
    if (X509_CRL_sort(crl) != 1 || X509_CRL_sign(crl, ca_key, EVP_sha256()) <= 0) {
        X509_CRL_free(crl);
        return nullptr;
    }
    return crl;
}

bool write_crl_file(const std::filesystem::path& path, X509_CRL* crl) {
    BIO* file = BIO_new_file(path.string().c_str(), "w");
    const bool ok = file && crl && PEM_write_bio_X509_CRL(file, crl) == 1;
    BIO_free(file);
    return ok;
}

X509* make_peer_certificate(EVP_PKEY* key, X509* ca, EVP_PKEY* ca_key,
                           long serial = 2) {
    X509* certificate = X509_new();
    if (!certificate) return nullptr;
    X509_set_version(certificate, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(certificate), serial);
    X509_gmtime_adj(X509_getm_notBefore(certificate), -60);
    X509_gmtime_adj(X509_getm_notAfter(certificate), 3600);
    X509_set_pubkey(certificate, key);
    X509_NAME* subject = X509_get_subject_name(certificate);
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>("DWE test peer"), -1, -1, 0);
    X509_set_issuer_name(certificate, X509_get_subject_name(ca));
    const bool ok = add_cert_extension(certificate, ca, NID_basic_constraints, "critical,CA:FALSE") &&
                    add_cert_extension(certificate, ca, NID_key_usage, "critical,digitalSignature,keyEncipherment") &&
                    add_cert_extension(certificate, ca, NID_ext_key_usage, "clientAuth,serverAuth") &&
                    add_cert_extension(certificate, ca, NID_subject_alt_name, "URI:spiffe://dwe/server/10") &&
                    X509_sign(certificate, ca_key, EVP_sha256()) > 0;
    if (!ok) { X509_free(certificate); return nullptr; }
    return certificate;
}

bool write_pem_files(const std::filesystem::path& ca_path,
                     const std::filesystem::path& cert_path,
                     const std::filesystem::path& key_path,
                     X509* ca, X509* peer, EVP_PKEY* key) {
    BIO* ca_file = BIO_new_file(ca_path.string().c_str(), "w");
    BIO* cert_file = BIO_new_file(cert_path.string().c_str(), "w");
    BIO* key_file = BIO_new_file(key_path.string().c_str(), "w");
    const bool ok = ca_file && cert_file && key_file &&
        PEM_write_bio_X509(ca_file, ca) == 1 &&
        PEM_write_bio_X509(cert_file, peer) == 1 &&
        PEM_write_bio_PrivateKey(key_file, key, nullptr, nullptr, 0, nullptr, nullptr) == 1;
    BIO_free(ca_file);
    BIO_free(cert_file);
    BIO_free(key_file);
    return ok;
}

bool drive_memory_bio_handshake(SSL* client, SSL* server) {
    SSL_set_connect_state(client);
    SSL_set_accept_state(server);
    bool client_done = false;
    bool server_done = false;
    for (int attempt = 0; attempt < 1000 && (!client_done || !server_done); ++attempt) {
        if (!client_done) {
            const int result = SSL_do_handshake(client);
            if (result == 1) client_done = true;
            else {
                const int error = SSL_get_error(client, result);
                if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) return false;
            }
        }
        if (!server_done) {
            const int result = SSL_do_handshake(server);
            if (result == 1) server_done = true;
            else {
                const int error = SSL_get_error(server, result);
                if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) return false;
            }
        }
    }
    return client_done && server_done;
}

} // namespace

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


    ServerControlFrame first{ServerControlFrameKind::Handoff, {1, 2, 3, 4, 5}};
    ServerControlFrame second{ServerControlFrameKind::Heartbeat, {}};
    auto first_wire = ServerControlFrameCodec::encode(first);
    auto second_wire = ServerControlFrameCodec::encode(second);
    check(first_wire.has_value() && second_wire.has_value(), "encode bounded control frames");
    if (first_wire && second_wire) {
        ServerControlFrameDecoder fragmented;
        std::vector<ServerControlFrame> decoded_frames;
        for (const auto byte : *first_wire) {
            check(fragmented.feed(std::span<const std::uint8_t>(&byte, 1), decoded_frames),
                  "accept one-byte TCP stream fragments");
        }
        check(decoded_frames.size() == 1 && decoded_frames[0].kind == first.kind &&
              decoded_frames[0].payload == first.payload,
              "reassemble a frame delivered one byte at a time");

        std::vector<std::uint8_t> coalesced = *first_wire;
        coalesced.insert(coalesced.end(), second_wire->begin(), second_wire->end());
        ServerControlFrameDecoder combined;
        decoded_frames.clear();
        check(combined.feed(coalesced, decoded_frames), "accept coalesced TCP frames");
        check(decoded_frames.size() == 2 && decoded_frames[0].payload == first.payload &&
              decoded_frames[1].kind == second.kind && decoded_frames[1].payload.empty(),
              "decode multiple frames from one stream read");

        ServerControlFrameLimits tiny;
        tiny.max_frame_bytes = 16;
        ServerControlFrameDecoder bounded(tiny);
        auto oversized = *first_wire;
        oversized[8] = 0;
        oversized[9] = 0;
        oversized[10] = 0;
        oversized[11] = 5;
        decoded_frames.clear();
        check(!bounded.feed(oversized, decoded_frames) && bounded.failed(),
              "reject declared payload above cap before allocation");

        ServerControlFrameLimits one_frame;
        one_frame.max_frames_per_feed = 1;
        ServerControlFrameDecoder capped(one_frame);
        decoded_frames.clear();
        check(!capped.feed(coalesced, decoded_frames) && capped.failed(),
              "cap completed frames emitted from one feed");
    }


    // Exercise a mutual-TLS handshake over paired memory BIOs.
    const auto suffix = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto temp = std::filesystem::temp_directory_path();
    const auto ca_path = temp / ("dwe-mtls-ca-" + suffix + ".pem");
    const auto cert_path = temp / ("dwe-mtls-peer-" + suffix + ".pem");
    const auto key_path = temp / ("dwe-mtls-key-" + suffix + ".pem");
    const auto crl_path = temp / ("dwe-mtls-crl-" + suffix + ".pem");
    const auto rotated_cert_path = temp / ("dwe-mtls-rotated-peer-" + suffix + ".pem");
    const auto rotated_key_path = temp / ("dwe-mtls-rotated-key-" + suffix + ".pem");
    EVP_PKEY* ca_key = make_ec_key();
    EVP_PKEY* peer_key = make_ec_key();
    X509* ca_certificate = ca_key ? make_ca_certificate(ca_key) : nullptr;
    X509* peer_certificate = peer_key && ca_certificate && ca_key
        ? make_peer_certificate(peer_key, ca_certificate, ca_key) : nullptr;
    EVP_PKEY* rotated_peer_key = make_ec_key();
    X509* rotated_peer_certificate = rotated_peer_key && ca_certificate && ca_key
        ? make_peer_certificate(rotated_peer_key, ca_certificate, ca_key, 3) : nullptr;
    const bool pem_ok = ca_key && peer_key && ca_certificate && peer_certificate &&
        write_pem_files(ca_path, cert_path, key_path, ca_certificate, peer_certificate, peer_key);
    const bool rotated_pem_ok = rotated_peer_key && rotated_peer_certificate &&
        write_pem_files(ca_path, rotated_cert_path, rotated_key_path,
                        ca_certificate, rotated_peer_certificate, rotated_peer_key);
    check(rotated_pem_ok, "generate replacement client certificate with the same ServerID identity");
    check(pem_ok, "generate test CA and server-to-server peer certificate");
    X509_CRL* revocation_list = pem_ok
        ? make_revocation_list(ca_certificate, ca_key, peer_certificate) : nullptr;
    const bool crl_file_ok = revocation_list && write_crl_file(crl_path, revocation_list);
    check(crl_file_ok, "generate a CA-signed CRL that revokes the test peer certificate");

    if (pem_ok) {
        OpenSslMtlsConfig config;
        config.certificate_chain_file = cert_path.string();
        config.private_key_file = key_path.string();
        config.trust_bundle_file = ca_path.string();

        SSL_CTX* server_context = SSL_CTX_new(TLS_server_method());
        SSL_CTX* client_context = SSL_CTX_new(TLS_client_method());
        SSL_CTX* rotated_server_context = SSL_CTX_new(TLS_server_method());
        SSL_CTX* rotated_client_context = SSL_CTX_new(TLS_client_method());
        OpenSslMtlsConfig rotated_client_config = config;
        rotated_client_config.certificate_chain_file = rotated_cert_path.string();
        rotated_client_config.private_key_file = rotated_key_path.string();
        OpenSslMtlsConfig rotated_server_config = config;
        rotated_server_config.revocation_list_file = crl_path.string();
        const bool contexts_ok = server_context && client_context &&
            rotated_server_context && rotated_client_context && rotated_pem_ok && crl_file_ok &&
            OpenSslMtlsPeerRegistry::configure_server_context(server_context, config) &&
            OpenSslMtlsPeerRegistry::configure_client_context(client_context, config) &&
            OpenSslMtlsPeerRegistry::configure_server_context(
                rotated_server_context, rotated_server_config) &&
            OpenSslMtlsPeerRegistry::configure_client_context(
                rotated_client_context, rotated_client_config);
        check(contexts_ok, "configure TLS endpoints with explicit CA and mutual certificates");

        if (contexts_ok) {
            // Exercise the non-blocking custom BIO against real loopback TCP sockets.
            dwe::network::TcpSocket listener;
            std::string listen_error;
            const bool listener_ok = listener.listen("127.0.0.1", 0, 16, &listen_error);
            check(listener_ok && listener.local_port() != 0,
                  "create non-blocking loopback listener for TLS runtime");
            if (listener_ok) {
                dwe::network::TcpSocket client_socket;
                int socket_error = 0;
                auto connect_status = client_socket.connect("127.0.0.1", listener.local_port(),
                                                              &socket_error);
                for (int attempt = 0; connect_status == dwe::network::TcpSocketStatus::InProgress &&
                                      attempt < 2000; ++attempt) {
                    connect_status = client_socket.finish_connect(&socket_error);
                    if (connect_status == dwe::network::TcpSocketStatus::InProgress)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(connect_status == dwe::network::TcpSocketStatus::Ok,
                      "complete non-blocking TCP connect before TLS");

                dwe::network::TcpSocket server_socket;
                auto accept_status = dwe::network::TcpSocketStatus::WouldBlock;
                for (int attempt = 0; connect_status == dwe::network::TcpSocketStatus::Ok &&
                                      accept_status == dwe::network::TcpSocketStatus::WouldBlock &&
                                      attempt < 2000; ++attempt) {
                    accept_status = listener.accept(server_socket, nullptr, nullptr, &socket_error);
                    if (accept_status == dwe::network::TcpSocketStatus::WouldBlock)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(accept_status == dwe::network::TcpSocketStatus::Ok,
                      "accept TCP socket for TLS server runtime");

                if (connect_status == dwe::network::TcpSocketStatus::Ok &&
                    accept_status == dwe::network::TcpSocketStatus::Ok) {
                    OpenSslMtlsControlChannelLimits channel_limits;
                    channel_limits.max_pending_frames = 1;
                    channel_limits.max_pending_bytes = 15;
                    OpenSslMtlsControlChannel client_connection(std::move(client_socket),
                        client_context, MtlsConnectionRole::Client, channel_limits);
                    OpenSslMtlsControlChannel server_connection(std::move(server_socket),
                        server_context, MtlsConnectionRole::Server, channel_limits);
                    const bool connections_valid =
                        client_connection.valid() && server_connection.valid();
                    check(connections_valid, "create TLS connections over custom TcpSocket BIO");

                    bool client_done = false;
                    bool server_done = false;
                    bool handshake_failed = false;
                    for (int attempt = 0; connections_valid && attempt < 10000 &&
                         (!client_done || !server_done) && !handshake_failed; ++attempt) {
                        if (!client_done) {
                            const auto step = client_connection.advance_handshake();
                            client_done = step.status == MtlsIoStatus::Complete;
                            if (step.status == MtlsIoStatus::Error ||
                                step.status == MtlsIoStatus::Closed) handshake_failed = true;
                        }
                        if (!server_done && !handshake_failed) {
                            const auto step = server_connection.advance_handshake();
                            server_done = step.status == MtlsIoStatus::Complete;
                            if (step.status == MtlsIoStatus::Error ||
                                step.status == MtlsIoStatus::Closed) handshake_failed = true;
                        }
                        if (!client_done || !server_done)
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                    check(!handshake_failed && client_done && server_done,
                          "complete mutual TLS handshake over loopback TCP custom BIO");

                    if (!handshake_failed && client_done && server_done) {
                        const ServerControlFrame status_frame{
                            ServerControlFrameKind::Status, {0x44, 0x57, 0x45}};
                        check(client_connection.queue(status_frame),
                              "queue framed control message within outbound limits");
                        check(!client_connection.queue(status_frame),
                              "reject outbound frame when pending-frame limit is reached");
                        std::vector<ServerControlFrame> received_frames;
                        bool transfer_failed = false;
                        for (int attempt = 0; attempt < 2000 &&
                             received_frames.empty() && !transfer_failed; ++attempt) {
                            const auto write_result = client_connection.pump_write();
                            if (write_result.status == ControlChannelStatus::Error ||
                                write_result.status == ControlChannelStatus::Closed ||
                                write_result.status == ControlChannelStatus::ProtocolError)
                                transfer_failed = true;
                            const auto read_result = server_connection.pump_read(received_frames);
                            if (read_result.status == ControlChannelStatus::Error ||
                                read_result.status == ControlChannelStatus::Closed ||
                                read_result.status == ControlChannelStatus::ProtocolError)
                                transfer_failed = true;
                            if (received_frames.empty())
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        }
                        check(!transfer_failed && received_frames.size() == 1 &&
                              received_frames.front().kind == status_frame.kind &&
                              received_frames.front().payload == status_frame.payload &&
                              client_connection.queued_bytes() == 0,
                              "deliver bounded DWSC control frame over encrypted mTLS channel");

                        OpenSslMtlsPeerRegistry connection_registry(2);
                        const MtlsServerIdentityMap allowed{
                            {"spiffe://dwe/server/10", ServerID{10}}};
                        check(server_connection.bind_authenticated_peer(
                                  connection_registry, 200, allowed),
                              "bind authenticated identity through TLS connection wrapper");
                        check(connection_registry.authenticated_peer(200).has_value(),
                              "TLS connection registers peer after handshake");
                        server_connection.close();
                        check(!connection_registry.authenticated_peer(200).has_value(),
                              "TLS connection close automatically unbinds peer identity");
                    }
                }
                listener.close();
            }

            // Exercise the listener/manager with a complete authenticated mTLS peer.
            {
                OpenSslMtlsPeerRegistry manager_registry(4);
                const MtlsServerIdentityMap manager_identities{
                    {"spiffe://dwe/server/10", ServerID{10}}};
                OpenSslMtlsControlPlaneLimits manager_limits;
                manager_limits.max_peers = 4;
                manager_limits.max_accepts_per_poll = 4;
                manager_limits.max_events_per_poll = 16;
                manager_limits.max_event_bytes_per_poll = 2u * 1024u * 1024u;
                manager_limits.max_global_pending_bytes = 4u * 1024u * 1024u;
                OpenSslMtlsControlPlane manager(
                    server_context, manager_registry, manager_identities, manager_limits);
                std::string manager_error;
                check(manager.listen("127.0.0.1", 0, 16, &manager_error) &&
                      manager.listening_port() != 0,
                      "start bounded mTLS multi-peer control-plane listener");

                if (manager.listening()) {
                    dwe::network::TcpSocket outbound_socket;
                    int native_error = 0;
                    auto status = outbound_socket.connect(
                        "127.0.0.1", manager.listening_port(), &native_error);
                    for (int attempt = 0;
                         status == dwe::network::TcpSocketStatus::InProgress && attempt < 2000;
                         ++attempt) {
                        status = outbound_socket.finish_connect(&native_error);
                        if (status == dwe::network::TcpSocketStatus::InProgress)
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    }
                    check(status == dwe::network::TcpSocketStatus::Ok,
                          "connect outbound socket to multi-peer manager");

                    if (status == dwe::network::TcpSocketStatus::Ok) {
                        OpenSslMtlsControlChannel client_channel(
                            std::move(outbound_socket), client_context, MtlsConnectionRole::Client);
                        std::vector<ControlPlaneEvent> manager_events;
                        bool client_handshake_done = false;
                        bool manager_authenticated = false;
                        bool manager_handshake_failed = false;
                        dwe::core::SessionId manager_session = 0;
                        for (int attempt = 0; attempt < 10000 &&
                             (!client_handshake_done || !manager_authenticated) &&
                             !manager_handshake_failed; ++attempt) {
                            if (!client_handshake_done) {
                                const auto step = client_channel.advance_handshake();
                                client_handshake_done = step.status == MtlsIoStatus::Complete;
                                if (step.status == MtlsIoStatus::Error ||
                                    step.status == MtlsIoStatus::Closed)
                                    manager_handshake_failed = true;
                            }
                            manager_events.clear();
                            manager.poll(manager_events);
                            for (const auto& event : manager_events) {
                                if (event.kind == ControlPlaneEventKind::PeerAuthenticated) {
                                    manager_authenticated = true;
                                    manager_session = event.session;
                                    check(event.server == ServerID{10},
                                          "manager maps the verified certificate URI to ServerID");
                                }
                            }
                            if (!client_handshake_done || !manager_authenticated)
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        }
                        check(!manager_handshake_failed && client_handshake_done &&
                              manager_authenticated && manager.peer_count() == 1 &&
                              manager.authenticated_peer_count() == 1,
                              "manager completes mTLS handshake and registers authenticated peer");

                        if (manager_authenticated) {
                            const ServerControlFrame inbound_frame{
                                ServerControlFrameKind::Status, {0x10, 0x20, 0x30}};
                            check(client_channel.queue(inbound_frame),
                                  "queue client-to-manager DWSC frame");
                            bool inbound_received = false;
                            bool manager_transfer_failed = false;
                            for (int attempt = 0; attempt < 2000 &&
                                 !inbound_received && !manager_transfer_failed; ++attempt) {
                                const auto write_result = client_channel.pump_write();
                                if (write_result.status == ControlChannelStatus::Error ||
                                    write_result.status == ControlChannelStatus::Closed ||
                                    write_result.status == ControlChannelStatus::ProtocolError)
                                    manager_transfer_failed = true;
                                manager_events.clear();
                                manager.poll(manager_events);
                                for (const auto& event : manager_events) {
                                    if (event.kind == ControlPlaneEventKind::FrameReceived) {
                                        inbound_received = event.session == manager_session &&
                                            event.server == ServerID{10} &&
                                            event.frame.kind == inbound_frame.kind &&
                                            event.frame.payload == inbound_frame.payload;
                                    }
                                }
                                if (!inbound_received)
                                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            check(!manager_transfer_failed && inbound_received,
                                  "manager emits decoded frames with the authenticated peer identity");

                            constexpr std::size_t burst_frame_count = 40;
                            for (std::size_t i = 0; i < burst_frame_count; ++i) {
                                const ServerControlFrame burst_frame{
                                    ServerControlFrameKind::Status,
                                    {static_cast<std::uint8_t>(i), 0x5A, 0xA5}};
                                check(client_channel.queue(burst_frame),
                                      "queue bounded inbound burst frame");
                            }
                            for (int attempt = 0; attempt < 4000 &&
                                 client_channel.queued_frames() != 0; ++attempt) {
                                const auto write_result = client_channel.pump_write();
                                if (write_result.status == ControlChannelStatus::Error ||
                                    write_result.status == ControlChannelStatus::Closed ||
                                    write_result.status == ControlChannelStatus::ProtocolError)
                                    manager_transfer_failed = true;
                            }
                            check(!manager_transfer_failed && client_channel.queued_frames() == 0,
                                  "flush the complete burst into the TCP stream");

                            std::size_t burst_received = 0;
                            for (int attempt = 0; attempt < 4000 &&
                                 burst_received < burst_frame_count; ++attempt) {
                                manager_events.clear();
                                manager.poll(manager_events);
                                for (const auto& event : manager_events) {
                                    if (event.kind == ControlPlaneEventKind::FrameReceived &&
                                        event.session == manager_session &&
                                        event.server == ServerID{10} &&
                                        event.frame.kind == ServerControlFrameKind::Status &&
                                        event.frame.payload.size() == 3 &&
                                        event.frame.payload[1] == 0x5A &&
                                        event.frame.payload[2] == 0xA5)
                                        ++burst_received;
                                }
                                if (burst_received < burst_frame_count)
                                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            check(!manager_transfer_failed &&
                                  burst_received == burst_frame_count &&
                                  manager.peer_count() == 1,
                                  "bounded event batches drain a legitimate frame burst without disconnecting the peer");

                            const ServerControlFrame outbound_frame{
                                ServerControlFrameKind::Heartbeat, {0xAA, 0xBB}};
                            check(manager.queue(manager_session, outbound_frame),
                                  "queue manager-to-client frame for authenticated session");
                            std::vector<ServerControlFrame> client_frames;
                            bool outbound_received = false;
                            for (int attempt = 0; attempt < 2000 && !outbound_received; ++attempt) {
                                manager_events.clear();
                                manager.poll(manager_events);
                                const auto read_result = client_channel.pump_read(client_frames);
                                if (read_result.status == ControlChannelStatus::Error ||
                                    read_result.status == ControlChannelStatus::Closed ||
                                    read_result.status == ControlChannelStatus::ProtocolError)
                                    manager_transfer_failed = true;
                                outbound_received = client_frames.size() == 1 &&
                                    client_frames.front().kind == outbound_frame.kind &&
                                    client_frames.front().payload == outbound_frame.payload;
                                if (!outbound_received)
                                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            check(!manager_transfer_failed && outbound_received,
                                  "manager delivers queued frames to the authenticated peer");

                            client_channel.close();
                            manager_events.clear();
                            for (int attempt = 0; attempt < 2000 &&
                                 manager.peer_count() != 0; ++attempt) {
                                manager.poll(manager_events);
                                if (manager.peer_count() != 0)
                                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                            check(manager.peer_count() == 0 &&
                                  !manager_registry.authenticated_peer(manager_session).has_value(),
                                  "manager disconnect cleanup removes the authenticated registry entry");
                        }
                        client_channel.close();
                    }
                }
                manager.close();
            }

            // Exercise the supervised service with a real loopback mTLS peer.
            {
                OpenSslMtlsPeerRegistry service_registry(4);
                OpenSslMtlsPeerRegistry client_registry(4);
                const MtlsServerIdentityMap service_identities{
                    {"spiffe://dwe/server/10", ServerID{10}}};
                OpenSslMtlsControlPlaneLimits service_plane_limits;
                service_plane_limits.max_peers = 4;
                service_plane_limits.max_accepts_per_poll = 4;
                service_plane_limits.max_events_per_poll = 16;
                service_plane_limits.max_event_bytes_per_poll = 2u * 1024u * 1024u;
                service_plane_limits.max_global_pending_bytes = 4u * 1024u * 1024u;

                auto service_manager = std::make_unique<OpenSslMtlsControlPlane>(
                    server_context, service_registry, service_identities,
                    service_plane_limits);
                std::string service_error;
                check(service_manager->listen("127.0.0.1", 0, 16, &service_error) &&
                      service_manager->listening_port() != 0,
                      "configure service listener before starting its I/O thread");
                const auto service_port = service_manager->listening_port();

                ControlPlaneServiceLimits service_limits;
                service_limits.heartbeat.interval = std::chrono::milliseconds(100);
                service_limits.heartbeat.timeout = std::chrono::milliseconds(300);
                ControlPlaneService service(std::move(service_manager), service_limits,
                                            service_plane_limits);
                check(service.start(), "start supervised control-plane service");

                OpenSslMtlsControlPlane client_manager(
                    nullptr, client_context, client_registry,
                    service_identities, service_plane_limits);
                dwe::core::SessionId client_session = 0;
                std::vector<ControlPlaneEvent> client_events;
                const auto answer_service_heartbeats = [&] {
                    for (const auto& event : client_events) {
                        if (event.kind != ControlPlaneEventKind::FrameReceived ||
                            event.frame.kind != ServerControlFrameKind::Heartbeat ||
                            event.frame.payload.size() != 9 || event.frame.payload[0] != 0)
                            continue;
                        auto pong = event.frame;
                        pong.payload[0] = 1;
                        (void)client_manager.queue(client_session, pong);
                    }
                };
                check(client_manager.connect_peer(
                          "127.0.0.1", service_port, ServerID{10},
                          "localhost", &client_session, &service_error) &&
                      client_session != 0,
                      "dial the service listener using outbound mTLS");

                bool client_authenticated = false;
                bool service_authenticated = false;
                dwe::core::SessionId service_session = 0;
                for (int attempt = 0; attempt < 10000 &&
                     (!client_authenticated || !service_authenticated); ++attempt) {
                    client_events.clear();
                    client_manager.poll(client_events);
                    answer_service_heartbeats();
                    for (const auto& event : client_events) {
                        if (event.kind == ControlPlaneEventKind::PeerAuthenticated &&
                            event.session == client_session &&
                            event.server == ServerID{10})
                            client_authenticated = true;
                    }
                    const auto service_events = service.drain_events(128);
                    for (const auto& event : service_events) {
                        if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated &&
                            event.server == ServerID{10}) {
                            service_authenticated = true;
                            service_session = event.session;
                        }
                    }
                    if (!client_authenticated || !service_authenticated)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(client_authenticated && service_authenticated &&
                      service_session != 0 && service_registry.size() == 1,
                      "service worker authenticates and registers the remote mTLS peer");

                const ServerControlFrame client_frame{
                    ServerControlFrameKind::Status, {0x51, 0x52, 0x53}};
                check(client_manager.queue(client_session, client_frame),
                      "queue client frame for supervised service");
                bool service_received = false;
                for (int attempt = 0; attempt < 4000 && !service_received; ++attempt) {
                    client_events.clear();
                    client_manager.poll(client_events);
                    answer_service_heartbeats();
                    const auto service_events = service.drain_events(128);
                    for (const auto& event : service_events) {
                        if (event.kind == ControlPlaneServiceEventKind::FrameReceived &&
                            event.session == service_session &&
                            event.server == ServerID{10} &&
                            event.frame.kind == client_frame.kind &&
                            event.frame.payload == client_frame.payload)
                            service_received = true;
                    }
                    if (!service_received)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(service_received,
                      "service forwards authenticated inbound DWSC frames to its event queue");

                const ServerControlFrame service_frame{
                    ServerControlFrameKind::Status, {0x61, 0x62}};
                check(service.queue(service_session, service_frame),
                      "accept outbound frame command on supervised service");
                bool client_received = false;
                for (int attempt = 0; attempt < 4000 && !client_received; ++attempt) {
                    client_events.clear();
                    client_manager.poll(client_events);
                    answer_service_heartbeats();
                    for (const auto& event : client_events) {
                        if (event.kind == ControlPlaneEventKind::FrameReceived &&
                            event.session == client_session &&
                            event.server == ServerID{10} &&
                            event.frame.kind == service_frame.kind &&
                            event.frame.payload == service_frame.payload)
                            client_received = true;
                    }
                    (void)service.drain_events(128);
                    if (!client_received)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(client_received,
                      "service sends queued DWSC frames over the authenticated mTLS session");
                check(service.health().heartbeat_timeouts == 0,
                      "matching heartbeat responses keep the authenticated peer healthy");

                // Stop answering pings and verify the service detects an unresponsive
                // authenticated peer, closes it, and publishes the timeout metric.
                bool heartbeat_timeout_detected = false;
                for (int attempt = 0; attempt < 1000 && !heartbeat_timeout_detected; ++attempt) {
                    heartbeat_timeout_detected = service.health().heartbeat_timeouts != 0;
                    if (!heartbeat_timeout_detected)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(heartbeat_timeout_detected,
                      "service closes a peer that misses its heartbeat response deadline");

                client_manager.close();
                service.stop();
                check(!service.running() && service_registry.size() == 0,
                      "service shutdown joins its worker and clears peer identities");
            }

            // Exercise service-owned outbound reconnect after an authenticated peer disconnects.
            {
                OpenSslMtlsPeerRegistry service_registry(4);
                OpenSslMtlsPeerRegistry accept_registry(4);
                const MtlsServerIdentityMap reconnect_identities{
                    {"spiffe://dwe/server/10", ServerID{10}}};
                OpenSslMtlsControlPlaneLimits reconnect_plane_limits;
                reconnect_plane_limits.max_peers = 4;
                reconnect_plane_limits.max_accepts_per_poll = 4;
                reconnect_plane_limits.max_events_per_poll = 16;
                reconnect_plane_limits.max_event_bytes_per_poll = 2u * 1024u * 1024u;
                reconnect_plane_limits.max_global_pending_bytes = 4u * 1024u * 1024u;

                auto reconnect_manager = std::make_unique<OpenSslMtlsControlPlane>(
                    nullptr, client_context, service_registry,
                    reconnect_identities, reconnect_plane_limits);
                ControlPlaneServiceLimits reconnect_service_limits;
                reconnect_service_limits.reconnect.initial_delay =
                    std::chrono::milliseconds(100);
                reconnect_service_limits.reconnect.max_delay =
                    std::chrono::milliseconds(100);
                reconnect_service_limits.reconnect.jitter_percent = 0;
                reconnect_service_limits.reconnect.max_attempts = 3;
                reconnect_service_limits.tls_rotation_grace_period =
                    std::chrono::milliseconds(20);
                ControlPlaneService reconnect_service(
                    std::move(reconnect_manager), reconnect_service_limits,
                    reconnect_plane_limits);
                check(reconnect_service.start(),
                      "start outbound-only control-plane service with reconnect policy");

                OpenSslMtlsControlPlane reconnect_acceptor(
                    server_context, client_context, accept_registry,
                    reconnect_identities, reconnect_plane_limits);
                std::string reconnect_error;
                check(reconnect_acceptor.listen("127.0.0.1", 0, 16, &reconnect_error),
                      "start listener for service reconnect test");
                const auto reconnect_port = reconnect_acceptor.listening_port();
                check(reconnect_port != 0 &&
                      reconnect_service.connect_peer(
                          "127.0.0.1", reconnect_port, ServerID{10}, "localhost"),
                      "submit desired outbound peer to the supervised service");

                int authenticated_events = 0;
                bool first_authentication = false;
                for (int attempt = 0; attempt < 10000 && !first_authentication; ++attempt) {
                    std::vector<ControlPlaneEvent> accept_events;
                    reconnect_acceptor.poll(accept_events);
                    for (const auto& event : reconnect_service.drain_events(128)) {
                        if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated &&
                            event.server == ServerID{10}) {
                            ++authenticated_events;
                            first_authentication = true;
                        }
                    }
                    if (!first_authentication)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(first_authentication && service_registry.size() == 1,
                      "service establishes and authenticates its desired outbound peer");

                reconnect_acceptor.close();
                bool disconnected = false;
                for (int attempt = 0; attempt < 4000 && !disconnected; ++attempt) {
                    for (const auto& event : reconnect_service.drain_events(128)) {
                        if (event.kind == ControlPlaneServiceEventKind::PeerDisconnected &&
                            event.server == ServerID{10})
                            disconnected = true;
                    }
                    if (!disconnected)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(disconnected && service_registry.size() == 0,
                      "service observes outbound disconnect and releases authenticated identity");
                const auto disconnected_health = reconnect_service.health();
                check(disconnected_health.scheduled_retries == 1 &&
                      disconnected_health.reconnect_attempts == 0 &&
                      disconnected_health.successful_reauthentications == 0,
                      "health snapshot reports one scheduled retry after peer disconnect");
                const auto disconnected_peers = reconnect_service.peer_health();
                check(disconnected_peers.size() == 1 &&
                      disconnected_peers.front().server == ServerID{10} &&
                      disconnected_peers.front().state == ControlPlanePeerState::RetryScheduled &&
                      disconnected_peers.front().retry_attempts == 1 &&
                      disconnected_peers.front().retry_in.count() >= 0,
                      "per-peer health reports scheduled retry and bounded backoff state");

                check(disconnected_peers.front().disconnect_count == 1 &&
                      disconnected_peers.front().connect_failure_count == 0 &&
                      disconnected_peers.front().heartbeat_timeout_count == 0 &&
                      disconnected_peers.front().last_failure ==
                          ControlPlanePeerFailureKind::TransportClosed &&
                      disconnected_peers.front().last_failure_reason ==
                          ControlPlaneFailureReason::TransportClosed &&
                      disconnected_peers.front().last_failure_retryable &&
                      !disconnected_peers.front().last_failure_message.empty(),
                      "per-peer diagnostics retain transport-close classification and retryability");

                check(reconnect_acceptor.listen(
                          "127.0.0.1", reconnect_port, 16, &reconnect_error),
                      "restore listener before the scheduled retry deadline");
                bool reauthenticated = false;
                for (int attempt = 0; attempt < 10000 && !reauthenticated; ++attempt) {
                    std::vector<ControlPlaneEvent> accept_events;
                    reconnect_acceptor.poll(accept_events);
                    for (const auto& event : reconnect_service.drain_events(128)) {
                        if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated &&
                            event.server == ServerID{10}) {
                            ++authenticated_events;
                            reauthenticated = true;
                        }
                    }
                    if (!reauthenticated)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(reauthenticated && authenticated_events == 2 &&
                      service_registry.size() == 1,
                      "service automatically redials and reauthenticates after backoff");
                const auto reconnected_health = reconnect_service.health();
                check(reconnected_health.reconnect_attempts == 1 &&
                      reconnected_health.successful_reauthentications == 1 &&
                      reconnected_health.scheduled_retries == 0 &&
                      reconnected_health.peers_with_exhausted_retries == 0,
                      "health snapshot reports retry dial and successful reauthentication");
                const auto connected_peers = reconnect_service.peer_health();
                check(connected_peers.size() == 1 &&
                      connected_peers.front().server == ServerID{10} &&
                      connected_peers.front().state == ControlPlanePeerState::Connected &&
                      connected_peers.front().session != 0 &&
                      connected_peers.front().retry_attempts == 0,
                      "per-peer health reports authenticated session after reauthentication");

                check(reconnect_service.retire_peer(ServerID{10}),
                      "admit graceful retirement for an authenticated desired peer");
                bool retirement_started = false;
                bool retirement_completed = false;
                bool retiring_health_observed = false;
                bool acceptor_received_close_notify = false;
                bool reauthenticated_after_retirement = false;
                for (int attempt = 0; attempt < 10000 &&
                     !reauthenticated_after_retirement; ++attempt) {
                    std::vector<ControlPlaneEvent> accept_events;
                    reconnect_acceptor.poll(accept_events);
                    for (const auto& event : accept_events) {
                        if (event.kind == ControlPlaneEventKind::PeerDisconnected &&
                            event.failure_reason ==
                                ControlPlaneFailureReason::AdministrativeShutdown)
                            acceptor_received_close_notify = true;
                    }
                    for (const auto& event : reconnect_service.drain_events(128)) {
                        if (event.server != ServerID{10}) continue;
                        if (event.kind == ControlPlaneServiceEventKind::PeerRetirementStarted)
                            retirement_started = true;
                        if (event.kind == ControlPlaneServiceEventKind::PeerRetired)
                            retirement_completed = true;
                        if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated) {
                            ++authenticated_events;
                            if (authenticated_events >= 3)
                                reauthenticated_after_retirement = true;
                        }
                    }
                    const auto retiring_snapshot = reconnect_service.peer_health();
                    if (!retiring_snapshot.empty() &&
                        retiring_snapshot.front().state == ControlPlanePeerState::Retiring)
                        retiring_health_observed = true;
                    if (!reauthenticated_after_retirement)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(retirement_started && retirement_completed,
                      "service reports graceful TLS retirement start and completion");
                check(retiring_health_observed,
                      "peer health exposes the Retiring state during TLS shutdown");
                check(acceptor_received_close_notify,
                      "remote manager reciprocates TLS close_notify before closing");
                check(reauthenticated_after_retirement && service_registry.size() == 1,
                      "desired outbound peer reconnects and reauthenticates after graceful retirement");
                const auto retirement_health = reconnect_service.health();
                check(retirement_health.reconnect_attempts == 2 &&
                      retirement_health.successful_reauthentications == 2,
                      "health metrics count graceful retirement reconnect and reauthentication");

                std::string rotation_context_error;
                check(reconnect_acceptor.rotate_contexts(
                          rotated_server_context, nullptr, &rotation_context_error),
                      "install server context that rejects the old client certificate via CRL");
                check(reconnect_service.rotate_tls_contexts(nullptr, rotated_client_context),
                      "queue replacement client context and certificate for automatic peer reauthentication");
                bool rotation_reported = false;
                bool rotation_retired_old_session = false;
                bool rotation_reauthenticated = false;
                bool rotation_close_notify_received = false;
                for (int attempt = 0; attempt < 10000 && !rotation_reauthenticated; ++attempt) {
                    std::vector<ControlPlaneEvent> accept_events;
                    reconnect_acceptor.poll(accept_events);
                    for (const auto& event : accept_events) {
                        if (event.kind == ControlPlaneEventKind::PeerDisconnected &&
                            event.failure_reason ==
                                ControlPlaneFailureReason::AdministrativeShutdown)
                            rotation_close_notify_received = true;
                    }
                    for (const auto& event : reconnect_service.drain_events(128)) {
                        if (event.server != ServerID{10} &&
                            event.kind != ControlPlaneServiceEventKind::TlsContextsRotated)
                            continue;
                        if (event.kind == ControlPlaneServiceEventKind::TlsContextsRotated &&
                            event.message.find("1 authenticated outbound session") !=
                                std::string::npos)
                            rotation_reported = true;
                        if (event.kind == ControlPlaneServiceEventKind::PeerRetired)
                            rotation_retired_old_session = true;
                        if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated) {
                            ++authenticated_events;
                            if (authenticated_events >= 4)
                                rotation_reauthenticated = true;
                        }
                    }
                    if (!rotation_reauthenticated)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(rotation_reported && rotation_retired_old_session,
                      "rotation schedules and gracefully retires the captured old session");
                check(rotation_close_notify_received,
                      "remote peer observes close_notify for rotation-driven retirement");
                check(rotation_reauthenticated && service_registry.size() == 1,
                      "rotation reconnects the desired peer using the replacement client context");
                const auto rotation_health = reconnect_service.health();
                check(rotation_health.reconnect_attempts == 3 &&
                      rotation_health.successful_reauthentications == 3,
                      "health metrics include rotation-driven reconnect and reauthentication");

                check(reconnect_service.remove_peer(ServerID{10}),
                      "queue explicit removal of an authenticated desired peer");
                bool removed = false;
                for (int attempt = 0; attempt < 4000 && !removed; ++attempt) {
                    std::vector<ControlPlaneEvent> accept_events;
                    reconnect_acceptor.poll(accept_events);
                    for (const auto& event : reconnect_service.drain_events(128)) {
                        if (event.kind == ControlPlaneServiceEventKind::PeerRemoved &&
                            event.server == ServerID{10})
                            removed = true;
                    }
                    if (!removed)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(removed && service_registry.size() == 0,
                      "explicit peer removal closes the session and releases local identity");

                bool unexpected_reauthentication = false;
                const auto no_retry_deadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
                while (std::chrono::steady_clock::now() < no_retry_deadline) {
                    std::vector<ControlPlaneEvent> accept_events;
                    reconnect_acceptor.poll(accept_events);
                    for (const auto& event : reconnect_service.drain_events(128)) {
                        if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated &&
                            event.server == ServerID{10})
                            unexpected_reauthentication = true;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(!unexpected_reauthentication && service_registry.size() == 0,
                      "removed desired peer is not automatically reconnected");

                check(!reconnect_service.remove_peer(ServerID{}),
                      "reject an empty peer-removal identity at API boundary");

                reconnect_service.stop();
                reconnect_acceptor.close();
                check(!reconnect_service.running() && service_registry.size() == 0,
                      "reconnect service shutdown clears outbound peer identity");
            }

            // Exercise a manager-initiated non-blocking TCP dial followed by client-side mTLS.
            {
                OpenSslMtlsPeerRegistry dialing_registry(4);
                OpenSslMtlsPeerRegistry accepting_registry(4);
                const MtlsServerIdentityMap outbound_identities{
                    {"spiffe://dwe/server/10", ServerID{10}}};
                OpenSslMtlsControlPlaneLimits outbound_limits;
                outbound_limits.max_peers = 4;
                outbound_limits.max_accepts_per_poll = 4;
                outbound_limits.max_events_per_poll = 16;
                outbound_limits.max_event_bytes_per_poll = 2u * 1024u * 1024u;
                outbound_limits.max_global_pending_bytes = 128u * 1024u;

                OpenSslMtlsControlPlane dialer(
                    nullptr, client_context, dialing_registry,
                    outbound_identities, outbound_limits);
                OpenSslMtlsControlPlane acceptor(
                    server_context, client_context, accepting_registry,
                    outbound_identities, outbound_limits);
                std::string outbound_error;
                check(acceptor.listen("127.0.0.1", 0, 16, &outbound_error),
                      "start listener for manager-initiated outbound peer test");

                dwe::core::SessionId dial_session = 0;
                check(acceptor.listening() &&
                      dialer.connect_peer("127.0.0.1", acceptor.listening_port(),
                                          ServerID{10}, "localhost",
                                          &dial_session, &outbound_error) &&
                      dial_session != 0,
                      "start non-blocking outbound TCP dial with an expected server identity");
                dwe::core::SessionId duplicate_session = 0;
                check(!dialer.connect_peer("127.0.0.1", acceptor.listening_port(),
                                           ServerID{10}, "localhost",
                                           &duplicate_session, &outbound_error) &&
                      duplicate_session == 0,
                      "reject a duplicate outbound dial to the same expected ServerID");

                std::vector<ControlPlaneEvent> dial_events;
                std::vector<ControlPlaneEvent> accept_events;
                dwe::core::SessionId accept_session = 0;
                bool dial_authenticated = false;
                bool accept_authenticated = false;
                for (int attempt = 0; attempt < 10000 &&
                     (!dial_authenticated || !accept_authenticated); ++attempt) {
                    dial_events.clear();
                    accept_events.clear();
                    dialer.poll(dial_events);
                    acceptor.poll(accept_events);
                    for (const auto& event : dial_events) {
                        if (event.kind == ControlPlaneEventKind::PeerAuthenticated &&
                            event.session == dial_session &&
                            event.server == ServerID{10})
                            dial_authenticated = true;
                    }
                    for (const auto& event : accept_events) {
                        if (event.kind == ControlPlaneEventKind::PeerAuthenticated &&
                            event.server == ServerID{10}) {
                            accept_authenticated = true;
                            accept_session = event.session;
                        }
                    }
                    if (!dial_authenticated || !accept_authenticated)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(dial_authenticated && accept_authenticated &&
                      dialer.authenticated_peer_count() == 1 &&
                      acceptor.authenticated_peer_count() == 1,
                      "both managers authenticate the outbound and inbound mTLS sessions");

                const ServerControlFrame dial_frame{
                    ServerControlFrameKind::Status, {0xD1, 0xA1}};
                check(dialer.queue(dial_session, dial_frame),
                      "queue a frame on the authenticated outbound session");
                bool dial_frame_received = false;
                for (int attempt = 0; attempt < 2000 && !dial_frame_received; ++attempt) {
                    dial_events.clear();
                    accept_events.clear();
                    dialer.poll(dial_events);
                    acceptor.poll(accept_events);
                    for (const auto& event : accept_events) {
                        if (event.kind == ControlPlaneEventKind::FrameReceived &&
                            event.session == accept_session &&
                            event.server == ServerID{10} &&
                            event.frame.kind == dial_frame.kind &&
                            event.frame.payload == dial_frame.payload)
                            dial_frame_received = true;
                    }
                    if (!dial_frame_received)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(dial_frame_received,
                      "deliver a control frame from the dialing manager to the acceptor");

                const ServerControlFrame accept_frame{
                    ServerControlFrameKind::Heartbeat, {0xAC, 0xCE}};
                check(acceptor.queue(accept_session, accept_frame),
                      "queue a response on the accepted outbound peer");
                bool accept_frame_received = false;
                for (int attempt = 0; attempt < 2000 && !accept_frame_received; ++attempt) {
                    dial_events.clear();
                    accept_events.clear();
                    dialer.poll(dial_events);
                    acceptor.poll(accept_events);
                    for (const auto& event : dial_events) {
                        if (event.kind == ControlPlaneEventKind::FrameReceived &&
                            event.session == dial_session &&
                            event.server == ServerID{10} &&
                            event.frame.kind == accept_frame.kind &&
                            event.frame.payload == accept_frame.payload)
                            accept_frame_received = true;
                    }
                    if (!accept_frame_received)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(accept_frame_received,
                      "deliver a control frame from the acceptor back to the dialing manager");

                dialer.close();
                acceptor.close();
                check(dialing_registry.size() == 0 && accepting_registry.size() == 0,
                      "closing both managers unbinds outbound and inbound peer identities");

                // A valid certificate is not sufficient if it belongs to a different
                // configured ServerID than the one the dial request targeted.
                OpenSslMtlsPeerRegistry mismatch_dial_registry(2);
                OpenSslMtlsPeerRegistry mismatch_accept_registry(2);
                OpenSslMtlsControlPlane mismatch_dialer(
                    nullptr, client_context, mismatch_dial_registry,
                    outbound_identities, outbound_limits);
                OpenSslMtlsControlPlane mismatch_acceptor(
                    server_context, client_context, mismatch_accept_registry,
                    outbound_identities, outbound_limits);
                check(mismatch_acceptor.listen("127.0.0.1", 0, 16, &outbound_error),
                      "start listener for outbound identity mismatch test");
                dwe::core::SessionId mismatch_session = 0;
                check(mismatch_acceptor.listening() &&
                      mismatch_dialer.connect_peer(
                          "127.0.0.1", mismatch_acceptor.listening_port(),
                          ServerID{99}, "localhost", &mismatch_session, &outbound_error),
                      "start outbound dial with an intentionally incorrect expected identity");
                bool mismatch_accept_authenticated = false;
                bool mismatch_connect_failed = false;
                bool mismatch_failure_retryable = true;
                ControlPlaneFailureReason mismatch_failure_reason =
                    ControlPlaneFailureReason::None;
                std::string mismatch_failure_diagnostic;
                for (int attempt = 0; attempt < 4000 &&
                     mismatch_dialer.peer_count() != 0; ++attempt) {
                    dial_events.clear();
                    accept_events.clear();
                    mismatch_dialer.poll(dial_events);
                    mismatch_acceptor.poll(accept_events);
                    for (const auto& event : dial_events) {
                        if (event.kind == ControlPlaneEventKind::PeerConnectFailed &&
                            event.session == mismatch_session) {
                            mismatch_connect_failed = true;
                            mismatch_failure_retryable = event.retryable;
                            mismatch_failure_reason = event.failure_reason;
                            mismatch_failure_diagnostic = event.diagnostic;
                        }
                    }
                    for (const auto& event : accept_events) {
                        if (event.kind == ControlPlaneEventKind::PeerAuthenticated)
                            mismatch_accept_authenticated = true;
                    }
                    if (mismatch_dialer.peer_count() != 0)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                check(mismatch_accept_authenticated &&
                      mismatch_dialer.authenticated_peer_count() == 0 &&
                      mismatch_dial_registry.size() == 0,
                      "reject and unbind a peer whose verified identity differs from the dial target");
                check(mismatch_connect_failed && !mismatch_failure_retryable,
                      "report an outbound identity mismatch as a permanent connection failure");
                check(mismatch_failure_reason == ControlPlaneFailureReason::PeerIdentity &&
                      mismatch_failure_diagnostic.find("does not match expected ServerID") !=
                          std::string::npos,
                      "report a structured peer-identity failure reason and diagnostic");
                mismatch_dialer.close();
                mismatch_acceptor.close();
            }

            SSL* server_tls = SSL_new(server_context);
            SSL* client_tls = SSL_new(client_context);
            BIO* client_bio = nullptr;
            BIO* server_bio = nullptr;
            const bool bio_ok = server_tls && client_tls &&
                BIO_new_bio_pair(&client_bio, 0, &server_bio, 0) == 1;
            check(bio_ok, "create paired in-memory TLS streams");
            if (bio_ok) {
                SSL_set_bio(client_tls, client_bio, client_bio);
                SSL_set_bio(server_tls, server_bio, server_bio);
                const bool handshake_ok = drive_memory_bio_handshake(client_tls, server_tls);
                check(handshake_ok, "complete mutual TLS handshake with trusted peer certificates");
                if (handshake_ok) {
                    const MtlsServerIdentityMap allowed{{"spiffe://dwe/server/10", ServerID{10}}};
                    const MtlsServerIdentityMap wrong{{"spiffe://dwe/server/99", ServerID{99}}};
                    OpenSslMtlsPeerRegistry inbound(2);
                    check(!inbound.bind_after_handshake(100, server_tls, wrong),
                          "reject URI SAN absent from explicit ServerID allow-list");
                    check(inbound.bind_after_handshake(100, server_tls, allowed),
                          "bind identity after verified mutual TLS handshake");
                    const auto identity = inbound.authenticated_peer(100);
                    check(identity && identity->server == ServerID{10},
                          "resolve authenticated TLS peer to configured ServerID");
                    check(!inbound.bind_after_handshake(101, server_tls, allowed),
                          "reject duplicate ServerID on another TLS session");
                    check(inbound.unbind(100) && !inbound.authenticated_peer(100),
                          "remove identity when TLS connection closes");
                }
            }
            if (server_tls) SSL_free(server_tls);
            if (client_tls) SSL_free(client_tls);
        }
        // Verify server-context rotation captures and gracefully retires authenticated
        // inbound sessions, while the remote desired outbound peer reconnects with a
        // replacement client certificate.
        {
            OpenSslMtlsPeerRegistry inbound_registry(4);
            OpenSslMtlsPeerRegistry remote_registry(4);
            const MtlsServerIdentityMap inbound_identities{
                {"spiffe://dwe/server/10", ServerID{10}}};
            OpenSslMtlsControlPlaneLimits rotation_limits;
            rotation_limits.max_peers = 4;
            rotation_limits.max_accepts_per_poll = 4;
            rotation_limits.max_events_per_poll = 16;
            rotation_limits.max_event_bytes_per_poll = 2u * 1024u * 1024u;
            rotation_limits.max_global_pending_bytes = 4u * 1024u * 1024u;

            auto inbound_manager = std::make_unique<OpenSslMtlsControlPlane>(
                server_context, client_context, inbound_registry,
                inbound_identities, rotation_limits);
            std::string inbound_listen_error;
            check(inbound_manager->listen("127.0.0.1", 0, 16, &inbound_listen_error),
                  "listen before starting inbound TLS rotation service");
            const auto inbound_port = inbound_manager->listening_port();

            ControlPlaneServiceLimits inbound_limits;
            inbound_limits.tls_rotation_grace_period = std::chrono::milliseconds(20);
            ControlPlaneService inbound_service(
                std::move(inbound_manager), inbound_limits, rotation_limits);
            check(inbound_service.start(), "start inbound TLS rotation service");

            auto remote_manager = std::make_unique<OpenSslMtlsControlPlane>(
                nullptr, client_context, remote_registry,
                inbound_identities, rotation_limits);
            ControlPlaneService remote_service(
                std::move(remote_manager), inbound_limits, rotation_limits);
            check(remote_service.start(), "start remote desired outbound TLS service");
            check(inbound_port != 0 &&
                  remote_service.connect_peer("127.0.0.1", inbound_port,
                                               ServerID{10}, "localhost"),
                  "connect remote desired peer to inbound rotation service");

            int inbound_authentications = 0;
            int remote_authentications = 0;
            dwe::core::SessionId inbound_session = 0;
            dwe::core::SessionId remote_session = 0;
            for (int attempt = 0; attempt < 10000 &&
                 (inbound_authentications == 0 || remote_authentications == 0); ++attempt) {
                for (const auto& event : inbound_service.drain_events(128))
                    if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated) {
                        ++inbound_authentications;
                        inbound_session = event.session;
                    }
                for (const auto& event : remote_service.drain_events(128))
                    if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated) {
                        ++remote_authentications;
                        remote_session = event.session;
                    }
                if (inbound_authentications == 0 || remote_authentications == 0)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            check(inbound_authentications == 1 && remote_authentications == 1 &&
                  inbound_registry.size() == 1 && remote_registry.size() == 1,
                  "both services authenticate the initial inbound/outbound session");

            const auto inbound_auth_peer = inbound_service.authenticated_peer(inbound_session);
            const auto remote_auth_peer = remote_service.authenticated_peer(remote_session);
            check(inbound_auth_peer && inbound_auth_peer->session == inbound_session &&
                  inbound_auth_peer->server == ServerID{10} &&
                  remote_auth_peer && remote_auth_peer->session == remote_session &&
                  remote_auth_peer->server == ServerID{10},
                  "mTLS service exposes authenticated identities for inbound and outbound sessions");
            check(inbound_service.rotate_tls_contexts(rotated_server_context, nullptr),
                  "rotate inbound service server context and schedule inbound retirement");
            check(remote_service.rotate_tls_contexts(nullptr, rotated_client_context),
                  "rotate remote client context to replacement certificate");

            bool inbound_rotation_reported = false;
            bool remote_rotation_reported = false;
            bool inbound_retired = false;
            bool remote_retired = false;
            for (int attempt = 0; attempt < 10000 &&
                 (inbound_authentications < 2 || remote_authentications < 2 ||
                  !inbound_retired || !remote_retired); ++attempt) {
                for (const auto& event : inbound_service.drain_events(128)) {
                    if (event.kind == ControlPlaneServiceEventKind::TlsContextsRotated &&
                        event.message.find("1 authenticated inbound session") != std::string::npos)
                        inbound_rotation_reported = true;
                    if (event.kind == ControlPlaneServiceEventKind::PeerRetired)
                        inbound_retired = true;
                    if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated)
                        ++inbound_authentications;
                }
                for (const auto& event : remote_service.drain_events(128)) {
                    if (event.kind == ControlPlaneServiceEventKind::TlsContextsRotated &&
                        event.message.find("1 authenticated outbound session") != std::string::npos)
                        remote_rotation_reported = true;
                    if (event.kind == ControlPlaneServiceEventKind::PeerRetired)
                        remote_retired = true;
                    if (event.kind == ControlPlaneServiceEventKind::PeerAuthenticated)
                        ++remote_authentications;
                }
                if (inbound_authentications < 2 || remote_authentications < 2 ||
                    !inbound_retired || !remote_retired)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            check(inbound_rotation_reported && inbound_retired,
                  "server-context rotation schedules and completes graceful inbound retirement");
            check(remote_rotation_reported && remote_retired,
                  "remote client-context rotation gracefully retires its exact outbound session");
            check(inbound_authentications >= 2 && remote_authentications >= 2 &&
                  inbound_registry.size() == 1 && remote_registry.size() == 1,
                  "remote desired peer reconnects with replacement certificate after inbound retirement");
            check(!inbound_service.authenticated_peer(inbound_session) &&
                  !remote_service.authenticated_peer(remote_session),
                  "retired session identities are removed from the authenticated transport view");

            remote_service.stop();
            inbound_service.stop();
            check(inbound_registry.size() == 0 && remote_registry.size() == 0,
                  "inbound and outbound rotation services release sessions on shutdown");
        }

        if (server_context) SSL_CTX_free(server_context);
        if (client_context) SSL_CTX_free(client_context);
        if (rotated_server_context) SSL_CTX_free(rotated_server_context);
        if (rotated_client_context) SSL_CTX_free(rotated_client_context);
    }

    if (pem_ok && crl_file_ok) {
        OpenSslMtlsConfig revoked_config;
        revoked_config.certificate_chain_file = cert_path.string();
        revoked_config.private_key_file = key_path.string();
        revoked_config.trust_bundle_file = ca_path.string();
        revoked_config.revocation_list_file = crl_path.string();
        SSL_CTX* revoked_server_context = SSL_CTX_new(TLS_server_method());
        SSL_CTX* revoked_client_context = SSL_CTX_new(TLS_client_method());
        const bool revoked_contexts_ok = revoked_server_context && revoked_client_context &&
            OpenSslMtlsPeerRegistry::configure_server_context(
                revoked_server_context, revoked_config) &&
            OpenSslMtlsPeerRegistry::configure_client_context(
                revoked_client_context, revoked_config);
        check(revoked_contexts_ok, "load explicit CRL and enable fail-closed revocation checks");

        OpenSslMtlsConfig missing_crl_config = revoked_config;
        missing_crl_config.revocation_list_file += ".missing";
        SSL_CTX* missing_crl_context = SSL_CTX_new(TLS_server_method());
        std::string missing_crl_error;
        check(missing_crl_context &&
              !OpenSslMtlsPeerRegistry::configure_server_context(
                  missing_crl_context, missing_crl_config, &missing_crl_error) &&
              !missing_crl_error.empty(),
              "fail context configuration when a required CRL cannot be loaded");
        if (missing_crl_context) SSL_CTX_free(missing_crl_context);

        if (revoked_contexts_ok) {
            SSL* revoked_server = SSL_new(revoked_server_context);
            SSL* revoked_client = SSL_new(revoked_client_context);
            BIO* revoked_client_bio = nullptr;
            BIO* revoked_server_bio = nullptr;
            const bool revoked_bios_ok = revoked_server && revoked_client &&
                BIO_new_bio_pair(&revoked_client_bio, 0, &revoked_server_bio, 0) == 1;
            check(revoked_bios_ok, "create in-memory streams for revoked-certificate handshake");
            if (revoked_bios_ok) {
                SSL_set_bio(revoked_client, revoked_client_bio, revoked_client_bio);
                SSL_set_bio(revoked_server, revoked_server_bio, revoked_server_bio);
                const bool revoked_handshake_ok =
                    drive_memory_bio_handshake(revoked_client, revoked_server);
                const bool client_rejected =
                    SSL_get_verify_result(revoked_client) == X509_V_ERR_CERT_REVOKED;
                const bool server_rejected =
                    SSL_get_verify_result(revoked_server) == X509_V_ERR_CERT_REVOKED;
                check(!revoked_handshake_ok && (client_rejected || server_rejected),
                      "reject a peer certificate listed in the configured CRL");
            }
            if (revoked_server) SSL_free(revoked_server);
            if (revoked_client) SSL_free(revoked_client);
        }
        if (revoked_server_context) SSL_CTX_free(revoked_server_context);
        if (revoked_client_context) SSL_CTX_free(revoked_client_context);
    }

    X509_CRL_free(revocation_list);
    X509_free(rotated_peer_certificate);
    X509_free(peer_certificate);
    X509_free(ca_certificate);
    EVP_PKEY_free(rotated_peer_key);
    EVP_PKEY_free(peer_key);
    EVP_PKEY_free(ca_key);
    std::error_code remove_error;
    std::filesystem::remove(ca_path, remove_error);
    std::filesystem::remove(cert_path, remove_error);
    std::filesystem::remove(key_path, remove_error);
    std::filesystem::remove(crl_path, remove_error);
    std::filesystem::remove(rotated_cert_path, remove_error);
    std::filesystem::remove(rotated_key_path, remove_error);

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "OpenSSL mTLS registry tests: PASS\n";
    return failures ? 1 : 0;
}
