#include "dwe/network/Authenticator.h"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <utility>

namespace dwe::network {

namespace {
constexpr char kLabel[] = "DWE token v1";
constexpr std::uint8_t kVersion = 1;
constexpr std::size_t kBodySize = 25;  // version + player + expiry + token id
constexpr std::size_t kTagSize = 16;

void put_u64(std::uint8_t* out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out[i] = static_cast<std::uint8_t>(v >> (56 - 8 * i));
}
std::uint64_t get_u64(const std::uint8_t* in) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | in[i];
    return v;
}
dwe::core::Digest256 token_tag(const dwe::core::HmacSha256& hmac, const std::uint8_t* body) {
    return hmac.compute({std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(kLabel), sizeof(kLabel) - 1),
                         std::span<const std::uint8_t>(body, kBodySize)});
}
} // namespace

TokenAuthenticator::TokenAuthenticator(Config config) : config_(std::move(config)) {
    if (config_.secret.size() < kMinSecretBytes) throw std::invalid_argument("login secret must be at least 16 bytes");
    if (config_.accept_also.size() + 1 > kMaxSecrets) throw std::invalid_argument("too many login secrets");
    verifiers_.emplace_back(config_.secret);
    for (const auto& old : config_.accept_also) {
        if (old.size() < kMinSecretBytes) throw std::invalid_argument("login secret must be at least 16 bytes");
        verifiers_.emplace_back(old);
    }
    if (!config_.unix_time) {
        config_.unix_time = [] {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
        };
    }
}

TokenAuthenticator::~TokenAuthenticator() {
    dwe::core::secure_zero(config_.secret.data(), config_.secret.size());
    for (auto& old : config_.accept_also) dwe::core::secure_zero(old.data(), old.size());
}

std::vector<std::uint8_t> TokenAuthenticator::issue(std::span<const std::uint8_t> secret, PlayerId player_id,
                                                    std::uint64_t expires_at_unix, std::uint64_t token_id) {
    std::vector<std::uint8_t> token(kTokenSize);
    token[0] = kVersion;
    put_u64(token.data() + 1, player_id);
    put_u64(token.data() + 9, expires_at_unix);
    put_u64(token.data() + 17, token_id);
    const dwe::core::HmacSha256 hmac(secret);
    const auto tag = token_tag(hmac, token.data());
    std::copy(tag.begin(), tag.begin() + static_cast<std::ptrdiff_t>(kTagSize), token.begin() + static_cast<std::ptrdiff_t>(kBodySize));
    return token;
}

AuthResult TokenAuthenticator::begin(AuthTicket, const AuthRequest& request, TimePoint) {
    const auto reject = [&](std::uint64_t Stats::*counter) {
        ++(stats_.*counter);
        return AuthResult{AuthStatus::Rejected, {}};
    };
    const auto& c = request.credentials;
    if (c.size() != kTokenSize || c[0] != kVersion) return reject(&Stats::rejected_malformed);

    // Signature first: nothing else in the token is trusted before this check passes. Every configured secret
    // is tried (all of them, always, so the time does not reveal which one matched).
    bool signed_by_a_known_secret = false;
    for (const auto& verifier : verifiers_) {
        const auto expected = token_tag(verifier, c.data());
        signed_by_a_known_secret = dwe::core::constant_time_equal(expected.data(), c.data() + kBodySize, kTagSize) || signed_by_a_known_secret;
    }
    if (!signed_by_a_known_secret) return reject(&Stats::rejected_bad_tag);

    const PlayerId player = get_u64(c.data() + 1);
    const std::uint64_t expires = get_u64(c.data() + 9);
    const std::uint64_t token_id = get_u64(c.data() + 17);
    const std::uint64_t now_unix = config_.unix_time();
    if (player == 0) return reject(&Stats::rejected_malformed);
    if (expires <= now_unix) return reject(&Stats::rejected_expired);

    if (config_.single_use) {
        if (used_.find(token_id) != used_.end()) return reject(&Stats::rejected_reused);
        if (used_.size() >= config_.max_remembered_tokens) {
            for (auto it = used_.begin(); it != used_.end();) {
                it = it->second <= now_unix ? used_.erase(it) : std::next(it);
            }
            if (used_.size() >= config_.max_remembered_tokens) return reject(&Stats::rejected_table_full);  // fail closed
        }
        used_[token_id] = expires;
    }
    ++stats_.accepted;
    AuthResult result;
    result.status = AuthStatus::Accepted;
    result.identity.player_id = player;
    return result;
}

} // namespace dwe::network
