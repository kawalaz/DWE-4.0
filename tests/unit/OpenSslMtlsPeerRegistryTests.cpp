#include "dwe/world/OpenSslMtlsPeerRegistry.h"
#include "dwe/world/OpenSslMtlsConnection.h"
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

X509* make_peer_certificate(EVP_PKEY* key, X509* ca, EVP_PKEY* ca_key) {
    X509* certificate = X509_new();
    if (!certificate) return nullptr;
    X509_set_version(certificate, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(certificate), 2);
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
    EVP_PKEY* ca_key = make_ec_key();
    EVP_PKEY* peer_key = make_ec_key();
    X509* ca_certificate = ca_key ? make_ca_certificate(ca_key) : nullptr;
    X509* peer_certificate = peer_key && ca_certificate && ca_key
        ? make_peer_certificate(peer_key, ca_certificate, ca_key) : nullptr;
    const bool pem_ok = ca_key && peer_key && ca_certificate && peer_certificate &&
        write_pem_files(ca_path, cert_path, key_path, ca_certificate, peer_certificate, peer_key);
    check(pem_ok, "generate test CA and server-to-server peer certificate");

    if (pem_ok) {
        OpenSslMtlsConfig config;
        config.certificate_chain_file = cert_path.string();
        config.private_key_file = key_path.string();
        config.trust_bundle_file = ca_path.string();

        SSL_CTX* server_context = SSL_CTX_new(TLS_server_method());
        SSL_CTX* client_context = SSL_CTX_new(TLS_client_method());
        const bool contexts_ok = server_context && client_context &&
            OpenSslMtlsPeerRegistry::configure_server_context(server_context, config) &&
            OpenSslMtlsPeerRegistry::configure_client_context(client_context, config);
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
                    OpenSslMtlsConnection client_connection(std::move(client_socket),
                        client_context, MtlsConnectionRole::Client);
                    OpenSslMtlsConnection server_connection(std::move(server_socket),
                        server_context, MtlsConnectionRole::Server);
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
                        const std::array<std::uint8_t, 7> tls_payload{
                            0x44, 0x57, 0x45, 0x2d, 0x54, 0x4c, 0x53};
                        std::array<std::uint8_t, 16> tls_received{};
                        std::size_t tls_sent = 0;
                        std::size_t tls_read = 0;
                        bool transfer_failed = false;
                        for (int attempt = 0; attempt < 2000 &&
                             tls_read < tls_payload.size() && !transfer_failed; ++attempt) {
                            if (tls_sent < tls_payload.size()) {
                                const auto write_result = client_connection.write(
                                    std::span<const std::uint8_t>(tls_payload.data() + tls_sent,
                                        tls_payload.size() - tls_sent));
                                if (write_result.status == MtlsIoStatus::Complete)
                                    tls_sent += write_result.bytes;
                                else if (write_result.status == MtlsIoStatus::Error ||
                                         write_result.status == MtlsIoStatus::Closed)
                                    transfer_failed = true;
                            }
                            if (tls_read < tls_payload.size()) {
                                const auto read_result = server_connection.read(
                                    std::span<std::uint8_t>(tls_received.data() + tls_read,
                                        tls_received.size() - tls_read));
                                if (read_result.status == MtlsIoStatus::Complete)
                                    tls_read += read_result.bytes;
                                else if (read_result.status == MtlsIoStatus::Error ||
                                         read_result.status == MtlsIoStatus::Closed)
                                    transfer_failed = true;
                            }
                            if (tls_read < tls_payload.size())
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        }
                        check(!transfer_failed && tls_sent == tls_payload.size() &&
                              tls_read == tls_payload.size() &&
                              std::equal(tls_payload.begin(), tls_payload.end(),
                                         tls_received.begin()),
                              "transfer application bytes through non-blocking encrypted TLS stream");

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
        if (server_context) SSL_CTX_free(server_context);
        if (client_context) SSL_CTX_free(client_context);
    }

    X509_free(peer_certificate);
    X509_free(ca_certificate);
    EVP_PKEY_free(peer_key);
    EVP_PKEY_free(ca_key);
    std::error_code remove_error;
    std::filesystem::remove(ca_path, remove_error);
    std::filesystem::remove(cert_path, remove_error);
    std::filesystem::remove(key_path, remove_error);

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "OpenSSL mTLS registry tests: PASS\n";
    return failures ? 1 : 0;
}
