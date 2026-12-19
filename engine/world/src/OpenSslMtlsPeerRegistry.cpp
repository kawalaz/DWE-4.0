#include "dwe/world/OpenSslMtlsPeerRegistry.h"

#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <openssl/x509_vfy.h>

#include <algorithm>
#include <memory>
#include <string_view>

namespace dwe::world {
namespace {

void set_error(std::string* out, const char* message) {
    if (out) *out = message;
}

void set_openssl_error(std::string* out, const char* operation) {
    if (!out) return;
    const auto code = ERR_get_error();
    if (!code) {
        *out = operation;
        return;
    }
    char detail[256]{};
    ERR_error_string_n(code, detail, sizeof(detail));
    *out = std::string(operation) + ": " + detail;
}

bool configure_common(SSL_CTX* context, const OpenSslMtlsConfig& config,
                      bool server, std::string* error) {
    if (!context || config.certificate_chain_file.empty() ||
        config.private_key_file.empty() || config.trust_bundle_file.empty() ||
        config.verify_depth < 1 || config.verify_depth > 32 ||
        (config.minimum_tls_version != TLS1_2_VERSION &&
         config.minimum_tls_version != TLS1_3_VERSION)) {
        set_error(error, "invalid mTLS context configuration");
        return false;
    }

    if (SSL_CTX_set_min_proto_version(context, config.minimum_tls_version) != 1) {
        set_openssl_error(error, "failed to set minimum TLS version");
        return false;
    }
    SSL_CTX_set_options(context, SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_verify_depth(context, config.verify_depth);

    if (SSL_CTX_load_verify_locations(context, config.trust_bundle_file.c_str(), nullptr) != 1) {
        set_openssl_error(error, "failed to load explicit trust bundle");
        return false;
    }

    if (!config.revocation_list_file.empty()) {
        X509_STORE* store = SSL_CTX_get_cert_store(context);
        X509_LOOKUP* lookup = store
            ? X509_STORE_add_lookup(store, X509_LOOKUP_file()) : nullptr;
        if (!lookup || X509_LOOKUP_load_file(
                lookup, config.revocation_list_file.c_str(), X509_FILETYPE_PEM) != 1) {
            set_openssl_error(error, "failed to load explicit certificate revocation list");
            return false;
        }
        if (X509_STORE_set_flags(
                store, X509_V_FLAG_CRL_CHECK | X509_V_FLAG_CRL_CHECK_ALL) != 1) {
            set_openssl_error(error, "failed to enable certificate revocation checking");
            return false;
        }
    }
    if (SSL_CTX_use_certificate_chain_file(context, config.certificate_chain_file.c_str()) != 1) {
        set_openssl_error(error, "failed to load local certificate chain");
        return false;
    }
    if (SSL_CTX_use_PrivateKey_file(context, config.private_key_file.c_str(), SSL_FILETYPE_PEM) != 1) {
        set_openssl_error(error, "failed to load local private key");
        return false;
    }
    if (SSL_CTX_check_private_key(context) != 1) {
        set_openssl_error(error, "certificate and private key do not match");
        return false;
    }

    // Both sides authenticate the other side. The server additionally refuses a
    // handshake that omits the client certificate.
    const int verify_mode = SSL_VERIFY_PEER | (server ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0);
    SSL_CTX_set_verify(context, verify_mode, nullptr);
    return true;
}

bool has_server_to_server_eku(X509* certificate) {
    int critical = 0;
    std::unique_ptr<EXTENDED_KEY_USAGE, decltype(&EXTENDED_KEY_USAGE_free)> usage(
        static_cast<EXTENDED_KEY_USAGE*>(X509_get_ext_d2i(certificate, NID_ext_key_usage, &critical, nullptr)),
        EXTENDED_KEY_USAGE_free);
    if (!usage) return false;
    bool client_auth = false;
    bool server_auth = false;
    for (int i = 0; i < sk_ASN1_OBJECT_num(usage.get()); ++i) {
        const ASN1_OBJECT* object = sk_ASN1_OBJECT_value(usage.get(), i);
        if (OBJ_obj2nid(object) == NID_client_auth) client_auth = true;
        if (OBJ_obj2nid(object) == NID_server_auth) server_auth = true;
    }
    return client_auth && server_auth;
}

bool extract_single_uri_san(X509* certificate, std::string& uri) {
    int critical = 0;
    std::unique_ptr<GENERAL_NAMES, decltype(&GENERAL_NAMES_free)> names(
        static_cast<GENERAL_NAMES*>(X509_get_ext_d2i(certificate, NID_subject_alt_name, &critical, nullptr)),
        GENERAL_NAMES_free);
    if (!names) return false;

    std::size_t uri_count = 0;
    std::string candidate;
    for (int i = 0; i < sk_GENERAL_NAME_num(names.get()); ++i) {
        const GENERAL_NAME* name = sk_GENERAL_NAME_value(names.get(), i);
        if (!name || name->type != GEN_URI) continue;
        ++uri_count;
        const ASN1_IA5STRING* value = name->d.uniformResourceIdentifier;
        if (!value) return false;
        const auto length = ASN1_STRING_length(value);
        const auto* data = ASN1_STRING_get0_data(value);
        if (length <= 0 || !data) return false;
        candidate.assign(reinterpret_cast<const char*>(data), static_cast<std::size_t>(length));
        if (candidate.find('\0') != std::string::npos) return false;
        if (std::any_of(candidate.begin(), candidate.end(), [](unsigned char ch) {
                return ch <= 0x20 || ch >= 0x7f;
            })) return false;
    }
    if (uri_count != 1 || candidate.empty()) return false;
    uri = std::move(candidate);
    return true;
}

} // namespace

bool OpenSslMtlsPeerRegistry::configure_server_context(
    SSL_CTX* context, const OpenSslMtlsConfig& config, std::string* error) {
    return configure_common(context, config, true, error);
}

bool OpenSslMtlsPeerRegistry::configure_client_context(
    SSL_CTX* context, const OpenSslMtlsConfig& config, std::string* error) {
    return configure_common(context, config, false, error);
}

bool OpenSslMtlsPeerRegistry::bind_after_handshake(
    dwe::core::SessionId session, SSL* tls, const MtlsServerIdentityMap& identities,
    std::string* error) {
    if (!session || !tls || SSL_is_init_finished(tls) != 1) {
        set_error(error, "TLS session is not established");
        return false;
    }
    if ((SSL_get_verify_mode(tls) & SSL_VERIFY_PEER) == 0 ||
        SSL_get_verify_result(tls) != X509_V_OK) {
        set_error(error, "peer certificate chain verification failed");
        return false;
    }

    std::unique_ptr<X509, decltype(&X509_free)> certificate(
        SSL_get_peer_certificate(tls), X509_free);
    if (!certificate) {
        set_error(error, "peer did not present a certificate");
        return false;
    }
    if (!has_server_to_server_eku(certificate.get())) {
        set_error(error, "peer certificate must allow both TLS client and server authentication");
        return false;
    }

    std::string uri;
    if (!extract_single_uri_san(certificate.get(), uri)) {
        set_error(error, "peer certificate must contain exactly one valid URI SAN");
        return false;
    }
    const auto mapped = identities.find(uri);
    if (mapped == identities.end() || !mapped->second) {
        set_error(error, "peer URI SAN is not mapped to an allowed ServerID");
        return false;
    }
    if (max_peers_ == 0 || sessions_.size() >= max_peers_ ||
        sessions_.contains(session) || peers_.contains(mapped->second.value)) {
        set_error(error, "peer registry capacity or uniqueness constraint rejected the connection");
        return false;
    }

    const AuthenticatedServerPeer peer{session, mapped->second};
    sessions_.emplace(session, peer);
    peers_.emplace(mapped->second.value, session);
    return true;
}

bool OpenSslMtlsPeerRegistry::unbind(dwe::core::SessionId session) {
    const auto it = sessions_.find(session);
    if (it == sessions_.end()) return false;
    peers_.erase(it->second.server.value);
    sessions_.erase(it);
    return true;
}

std::optional<AuthenticatedServerPeer> OpenSslMtlsPeerRegistry::authenticated_peer(
    dwe::core::SessionId session) const {
    const auto it = sessions_.find(session);
    if (it == sessions_.end()) return std::nullopt;
    return it->second;
}

} // namespace dwe::world
