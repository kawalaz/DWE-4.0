#include "dwe/world/OpenSslPlayerReconnectCredentialCrypto.h"

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <climits>
#include <chrono>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <utility>

namespace dwe::world {
namespace {

void set_error(std::string* error, const char* message) {
    if (error) *error = message;
}

using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

std::uint64_t unix_now() {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(now).count());
}

} // namespace

struct OpenSslPlayerReconnectCredentialSigner::Impl {
    PkeyPtr key{nullptr, EVP_PKEY_free};
    ServerID issuer{};
    std::string key_id;
    PlayerReconnectCredentialPolicy policy{};
};

OpenSslPlayerReconnectCredentialSigner::OpenSslPlayerReconnectCredentialSigner(
    std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
OpenSslPlayerReconnectCredentialSigner::~OpenSslPlayerReconnectCredentialSigner() = default;
OpenSslPlayerReconnectCredentialSigner::OpenSslPlayerReconnectCredentialSigner(
    OpenSslPlayerReconnectCredentialSigner&&) noexcept = default;
OpenSslPlayerReconnectCredentialSigner&
OpenSslPlayerReconnectCredentialSigner::operator=(
    OpenSslPlayerReconnectCredentialSigner&&) noexcept = default;

std::unique_ptr<OpenSslPlayerReconnectCredentialSigner>
OpenSslPlayerReconnectCredentialSigner::from_private_key_pem(
    std::string_view pem, ServerID issuer, std::string key_id, std::string* error) {
    if (pem.empty() || pem.size() > static_cast<std::size_t>(INT_MAX) ||
        !issuer || !player_reconnect_credential_detail::valid_key_id(key_id, 64)) {
        set_error(error, "invalid Ed25519 issuer key configuration");
        return nullptr;
    }

    BIO* raw_bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (!raw_bio) {
        set_error(error, "failed to allocate private-key input buffer");
        return nullptr;
    }
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(raw_bio, BIO_free);
    PkeyPtr key(PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr), EVP_PKEY_free);
    if (!key || EVP_PKEY_base_id(key.get()) != EVP_PKEY_ED25519) {
        set_error(error, "issuer private key must be a valid Ed25519 PEM key");
        return nullptr;
    }

    auto impl = std::make_unique<Impl>();
    impl->key = std::move(key);
    impl->issuer = issuer;
    impl->key_id = std::move(key_id);
    return std::unique_ptr<OpenSslPlayerReconnectCredentialSigner>(
        new OpenSslPlayerReconnectCredentialSigner(std::move(impl)));
}

bool OpenSslPlayerReconnectCredentialSigner::sign(
    const PlayerReconnectCredentialClaims& claims,
    std::span<std::uint8_t, 64> signature) const {
    if (!impl_ || claims.issuer != impl_->issuer || claims.key_id != impl_->key_id)
        return false;
    const auto bytes = player_reconnect_credential_signing_bytes(claims, impl_->policy);
    if (!bytes) return false;

    EVP_MD_CTX* raw_context = EVP_MD_CTX_new();
    if (!raw_context) return false;
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
        raw_context, EVP_MD_CTX_free);
    if (EVP_DigestSignInit(context.get(), nullptr, nullptr, nullptr,
                           impl_->key.get()) != 1)
        return false;
    std::size_t signature_size = signature.size();
    return EVP_DigestSign(context.get(), signature.data(), &signature_size,
                          bytes->data(), bytes->size()) == 1 &&
           signature_size == signature.size();
}

struct OpenSslPlayerReconnectCredentialKeyring::Impl {
    struct Entry {
        PkeyPtr key{nullptr, EVP_PKEY_free};
        std::uint64_t not_before{0};
        std::uint64_t not_after{UINT64_MAX};
        bool revoked{false};
    };
    using Key = std::pair<std::uint64_t, std::string>;
    explicit Impl(std::size_t maximum) : max_entries(maximum) {}
    const std::size_t max_entries;
    mutable std::shared_mutex mutex;
    std::map<Key, Entry> entries;
};

OpenSslPlayerReconnectCredentialKeyring::OpenSslPlayerReconnectCredentialKeyring(
    std::size_t max_entries) : impl_(std::make_unique<Impl>(max_entries)) {}
OpenSslPlayerReconnectCredentialKeyring::~OpenSslPlayerReconnectCredentialKeyring() = default;

bool OpenSslPlayerReconnectCredentialKeyring::add_public_key(
    ServerID issuer, std::string key_id,
    std::span<const std::uint8_t, 32> public_key,
    std::uint64_t not_before_unix, std::uint64_t not_after_unix) {
    if (!impl_ || !issuer ||
        !player_reconnect_credential_detail::valid_key_id(key_id, 64) ||
        not_after_unix <= not_before_unix)
        return false;

    PkeyPtr key(EVP_PKEY_new_raw_public_key(
        EVP_PKEY_ED25519, nullptr, public_key.data(), public_key.size()), EVP_PKEY_free);
    if (!key) return false;

    std::unique_lock lock(impl_->mutex);
    if (impl_->max_entries == 0 || impl_->entries.size() >= impl_->max_entries)
        return false;
    const Impl::Key id{issuer.value, std::move(key_id)};
    if (impl_->entries.contains(id)) return false;
    Impl::Entry entry;
    entry.key = std::move(key);
    entry.not_before = not_before_unix;
    entry.not_after = not_after_unix;
    impl_->entries.emplace(id, std::move(entry));
    return true;
}

bool OpenSslPlayerReconnectCredentialKeyring::revoke(
    ServerID issuer, std::string_view key_id) {
    if (!impl_ || !issuer || key_id.empty()) return false;
    std::unique_lock lock(impl_->mutex);
    const auto it = impl_->entries.find(Impl::Key{issuer.value, std::string(key_id)});
    if (it == impl_->entries.end() || it->second.revoked) return false;
    it->second.revoked = true;
    return true;
}

std::size_t OpenSslPlayerReconnectCredentialKeyring::size() const {
    if (!impl_) return 0;
    std::shared_lock lock(impl_->mutex);
    return impl_->entries.size();
}

PlayerReconnectCredentialStatus
OpenSslPlayerReconnectCredentialKeyring::verify_signature(
    ServerID issuer, std::string_view key_id,
    std::span<const std::uint8_t> signing_bytes,
    std::span<const std::uint8_t, 64> signature) const {
    return verify_signature_at(issuer, key_id, signing_bytes, signature, unix_now());
}

PlayerReconnectCredentialStatus
OpenSslPlayerReconnectCredentialKeyring::verify_signature_at(
    ServerID issuer, std::string_view key_id,
    std::span<const std::uint8_t> signing_bytes,
    std::span<const std::uint8_t, 64> signature,
    std::uint64_t now_unix) const {
    if (!impl_ || !issuer || signing_bytes.empty() ||
        !player_reconnect_credential_detail::valid_key_id(key_id, 64))
        return PlayerReconnectCredentialStatus::InvalidStructure;

    std::shared_lock lock(impl_->mutex);
    const auto it = impl_->entries.find(Impl::Key{issuer.value, std::string(key_id)});
    if (it == impl_->entries.end() || it->second.revoked ||
        now_unix < it->second.not_before || now_unix >= it->second.not_after)
        return PlayerReconnectCredentialStatus::UnknownOrRevokedKey;

    EVP_MD_CTX* raw_context = EVP_MD_CTX_new();
    if (!raw_context) return PlayerReconnectCredentialStatus::InvalidSignature;
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(
        raw_context, EVP_MD_CTX_free);
    if (EVP_DigestVerifyInit(context.get(), nullptr, nullptr, nullptr,
                             it->second.key.get()) != 1)
        return PlayerReconnectCredentialStatus::InvalidSignature;
    const int result = EVP_DigestVerify(
        context.get(), signature.data(), signature.size(),
        signing_bytes.data(), signing_bytes.size());
    return result == 1 ? PlayerReconnectCredentialStatus::Valid
                       : PlayerReconnectCredentialStatus::InvalidSignature;
}

} // namespace dwe::world
