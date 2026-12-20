#include "dwe/world/OpenSslMtlsControlPlane.h"
#include "dwe/world/OpenSslMtlsPeerRegistry.h"

#include <openssl/ec.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>

#include <chrono>
#include <cerrno>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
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
               const char* port_file) {
    SSL_CTX* context = SSL_CTX_new(TLS_server_method());
    if (!context) return 10;
    OpenSslMtlsConfig config;
    config.certificate_chain_file = cert;
    config.private_key_file = key;
    config.trust_bundle_file = ca;
    std::string error;
    if (!OpenSslMtlsPeerRegistry::configure_server_context(context, config, &error)) {
        SSL_CTX_free(context); return 11;
    }
    OpenSslMtlsPeerRegistry registry(4);
    const MtlsServerIdentityMap identities{{"spiffe://dwe/server/11", ServerID{11}}};
    OpenSslMtlsControlPlane manager(context, registry, identities, test_limits());
    SSL_CTX_free(context);
    if (!manager.listen("127.0.0.1", 0, 16, &error)) return 12;
    {
        std::ofstream port_out(port_file, std::ios::trunc);
        if (!port_out) return 13;
        port_out << manager.listening_port() << std::endl;
    }

    bool got_ping = false;
    bool queued_pong = false;
    bool disconnected = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < deadline && !disconnected) {
        std::vector<ControlPlaneEvent> events;
        manager.poll(events);
        for (const auto& event : events) {
            if (event.kind == ControlPlaneEventKind::PeerAuthenticated &&
                event.server != ServerID{11}) return 14;
            if (event.kind == ControlPlaneEventKind::FrameReceived &&
                event.frame.kind == ServerControlFrameKind::Status &&
                event.frame.payload == std::vector<std::uint8_t>{0x50, 0x49, 0x4e, 0x47}) {
                got_ping = true;
                queued_pong = manager.queue(event.session, {
                    ServerControlFrameKind::Status, {0x50, 0x4f, 0x4e, 0x47}});
                if (!queued_pong) return 15;
            }
            if (event.kind == ControlPlaneEventKind::PeerDisconnected) disconnected = true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return got_ping && queued_pong && disconnected && registry.size() == 0 ? 0 : 16;
}

int run_client(const char* ca, const char* cert, const char* key,
               const char* port_file) {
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

    SSL_CTX* context = SSL_CTX_new(TLS_client_method());
    if (!context) return 21;
    OpenSslMtlsConfig config;
    config.certificate_chain_file = cert;
    config.private_key_file = key;
    config.trust_bundle_file = ca;
    std::string error;
    if (!OpenSslMtlsPeerRegistry::configure_client_context(context, config, &error)) {
        SSL_CTX_free(context); return 22;
    }
    OpenSslMtlsPeerRegistry registry(4);
    const MtlsServerIdentityMap identities{{"spiffe://dwe/server/10", ServerID{10}}};
    OpenSslMtlsControlPlane manager(nullptr, context, registry, identities, test_limits());
    SSL_CTX_free(context);
    dwe::core::SessionId session = 0;
    if (!manager.connect_peer("127.0.0.1", port, ServerID{10}, "localhost",
                              &session, &error) || !session) return 23;

    bool authenticated = false;
    bool sent_ping = false;
    bool got_pong = false;
    const auto stop = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < stop && !got_pong) {
        std::vector<ControlPlaneEvent> events;
        manager.poll(events);
        for (const auto& event : events) {
            if (event.kind == ControlPlaneEventKind::PeerConnectFailed) return 24;
            if (event.kind == ControlPlaneEventKind::PeerAuthenticated) {
                if (event.server != ServerID{10}) return 25;
                authenticated = true;
            }
            if (event.kind == ControlPlaneEventKind::FrameReceived &&
                event.frame.kind == ServerControlFrameKind::Status &&
                event.frame.payload == std::vector<std::uint8_t>{0x50, 0x4f, 0x4e, 0x47}) {
                got_pong = true;
            }
        }
        if (authenticated && !sent_ping) {
            sent_ping = manager.queue(session, {
                ServerControlFrameKind::Status, {0x50, 0x49, 0x4e, 0x47}});
            if (!sent_ping) return 26;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return authenticated && sent_ping && got_pong ? 0 : 27;
}

#if !defined(_WIN32)
pid_t spawn(const std::filesystem::path& executable,
            const std::vector<std::string>& arguments) {
    const pid_t pid = fork();
    if (pid != 0) return pid;

    std::vector<char*> child_argv;
    child_argv.reserve(arguments.size() + 2);
    child_argv.push_back(const_cast<char*>(executable.c_str()));
    for (const auto& argument : arguments)
        child_argv.push_back(const_cast<char*>(argument.c_str()));
    child_argv.push_back(nullptr);
    execv(executable.c_str(), child_argv.data());
    _exit(127);
}

bool wait_for_process(pid_t pid, std::chrono::milliseconds timeout, int& status) {
    if (pid <= 0) return false;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const pid_t result = waitpid(pid, &status, WNOHANG);
        if (result == pid) return true;
        if (result < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    // Never leave a hung child or zombie behind when the integration test times out.
    if (kill(pid, SIGTERM) != 0 && errno != ESRCH) return false;
    const auto terminate_deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < terminate_deadline) {
        const pid_t result = waitpid(pid, &status, WNOHANG);
        if (result == pid) return false;
        if (result < 0) {
            if (errno == EINTR) continue;
            return errno == ECHILD;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (kill(pid, SIGKILL) != 0 && errno != ESRCH) return false;
    while (true) {
        const pid_t result = waitpid(pid, &status, 0);
        if (result == pid) return false;
        if (result < 0 && errno == EINTR) continue;
        return result < 0 && errno == ECHILD;
    }
}
#endif
} // namespace

int main(int argc, char** argv) {
    if (argc == 6 && std::string(argv[1]) == "--server")
        return run_server(argv[2], argv[3], argv[4], argv[5]);
    if (argc == 6 && std::string(argv[1]) == "--client")
        return run_client(argv[2], argv[3], argv[4], argv[5]);

#if defined(_WIN32)
    std::cout << "mTLS separate-process test skipped on Windows\n";
    return 0;
#else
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
    const auto port_file = temp / ("dwe-process-port-" + suffix + ".txt");

    EVP_PKEY* ca_key = make_key();
    EVP_PKEY* server_key_value = make_key();
    EVP_PKEY* client_key_value = make_key();
    X509* ca = ca_key ? make_certificate(ca_key, nullptr, nullptr, 1, "DWE Test CA", "", true) : nullptr;
    X509* server = server_key_value && ca && ca_key
        ? make_certificate(server_key_value, ca, ca_key, 2, "DWE Server 10",
                           "spiffe://dwe/server/10", false) : nullptr;
    X509* client = client_key_value && ca && ca_key
        ? make_certificate(client_key_value, ca, ca_key, 3, "DWE Server 11",
                           "spiffe://dwe/server/11", false) : nullptr;
    const bool files_ok = ca && server && client &&
        write_pem(ca_path, ca) && write_pem(server_cert, server) &&
        write_key(server_key, server_key_value) &&
        write_pem(client_cert, client) && write_key(client_key, client_key_value);
    check(files_ok, "generate a test CA and distinct server identities");
    EVP_PKEY_free(ca_key);
    EVP_PKEY_free(server_key_value);
    EVP_PKEY_free(client_key_value);
    X509_free(ca);
    X509_free(server);
    X509_free(client);

    if (files_ok) {
        const auto executable = std::filesystem::absolute(argv[0]);
        const pid_t server_pid = spawn(executable, {
            "--server", ca_path.string(), server_cert.string(), server_key.string(),
            port_file.string()});
        check(server_pid > 0, "spawn independent target server process");
        if (server_pid > 0) {
            const pid_t client_pid = spawn(executable, {
                "--client", ca_path.string(), client_cert.string(), client_key.string(),
                port_file.string()});
            check(client_pid > 0, "spawn independent requesting server process");

            int client_status = 0;
            int server_status = 0;
            const bool client_finished = client_pid > 0 &&
                wait_for_process(client_pid, std::chrono::seconds(20), client_status);
            if (client_pid > 0)
                check(client_finished && WIFEXITED(client_status) && WEXITSTATUS(client_status) == 0,
                      "requesting process authenticates target and receives encrypted response");

            const bool server_finished = wait_for_process(
                server_pid, std::chrono::seconds(20), server_status);
            check(server_finished && WIFEXITED(server_status) && WEXITSTATUS(server_status) == 0,
                  "target process authenticates requester, handles frame, and cleans up");
        }
    }

    std::error_code ignored;
    std::filesystem::remove(ca_path, ignored);
    std::filesystem::remove(server_cert, ignored);
    std::filesystem::remove(server_key, ignored);
    std::filesystem::remove(client_cert, ignored);
    std::filesystem::remove(client_key, ignored);
    std::filesystem::remove(port_file, ignored);

    if (failures) std::cerr << failures << " failure(s)\n";
    else std::cout << "OpenSSL mTLS separate-process integration: PASS\n";
    return failures ? 1 : 0;
#endif
}
