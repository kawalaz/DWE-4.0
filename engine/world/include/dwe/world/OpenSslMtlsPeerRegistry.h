#pragma once

#include "dwe/world/AuthenticatedServerTransport.h"

#include <openssl/ssl.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace dwe::world {

// Explicit trust mapping. The URI SAN is an identity, not a DNS lookup or a frame field.
using MtlsServerIdentityMap = std::unordered_map<std::string, ServerID>;

struct OpenSslMtlsConfig {
    std::string certificate_chain_file;
    std::string private_key_file;
    std::string trust_bundle_file;
    // Optional PEM CRL bundle. When set, every certificate in the verified chain
    // must pass CRL checking; a missing/unavailable CRL fails verification closed.
    std::string revocation_list_file;
    int minimum_tls_version{TLS1_2_VERSION};
    int verify_depth{6};
};

// Owns only the authenticated-session registry. Socket accept, SSL_accept/SSL_connect,
// deadlines and I/O belong to the control-plane runtime and must run off the world thread.
class OpenSslMtlsPeerRegistry final : public IAuthenticatedServerTransport {
public:
    explicit OpenSslMtlsPeerRegistry(std::size_t max_peers = 256) : max_peers_(max_peers) {}

    static bool configure_server_context(SSL_CTX* context, const OpenSslMtlsConfig& config,
                                         std::string* error = nullptr);
    static bool configure_client_context(SSL_CTX* context, const OpenSslMtlsConfig& config,
                                         std::string* error = nullptr);

    // Serialize all registry calls on the control-plane owner thread. Call only after
    // SSL_accept/SSL_connect has completed successfully. This method
    // independently checks handshake completion, OpenSSL's chain-verification result,
    // server-to-server clientAuth + serverAuth EKUs and exactly one URI SAN mapped by the explicit allow-list.
    bool bind_after_handshake(dwe::core::SessionId session, SSL* tls,
                              const MtlsServerIdentityMap& identities,
                              std::string* error = nullptr);

    bool unbind(dwe::core::SessionId session);
    std::optional<AuthenticatedServerPeer> authenticated_peer(
        dwe::core::SessionId session) const override;
    std::size_t size() const noexcept { return sessions_.size(); }

private:
    std::size_t max_peers_;
    std::unordered_map<dwe::core::SessionId, AuthenticatedServerPeer> sessions_;
    std::unordered_map<std::uint64_t, dwe::core::SessionId> peers_;
};

} // namespace dwe::world
