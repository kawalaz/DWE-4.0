#pragma once

// Small, dependency-free cryptographic helpers used by the DWE handshake (cookies, tokens) and the
// per-packet authentication tag.
//
// IMPORTANT: these are straightforward implementations of SHA-256 (FIPS 180-4) and HMAC (RFC 2104 /
// RFC 4231), checked against independent implementations (Python hashlib/hmac) on known vectors and
// on thousands of random inputs. They are NOT audited and make no claim of resistance to side channels
// beyond avoiding secret-dependent branches and table indices. For production, replace them with a
// vetted library (libsodium, OpenSSL, or the platform crypto API) behind the same interface.

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <span>
#include <vector>

namespace dwe::core {

using Digest256 = std::array<std::uint8_t, 32>;

class Sha256 {
public:
    Sha256() { reset(); }
    void reset();
    // A zero-length update is a no-op and permits data == nullptr.
    // For non-zero lengths, data must point to at least length readable bytes.
    void update(const std::uint8_t* data, std::size_t length);
    void update(std::span<const std::uint8_t> data) { update(data.data(), data.size()); }
    // Returns the digest and wipes the internal state/buffer. Call reset() before reuse.
    Digest256 finish();
    // Overwrites the internal state (it may hold key-derived material).
    void wipe();

    static Digest256 hash(std::span<const std::uint8_t> data);

private:
    void compress(const std::uint8_t* block);
    std::uint32_t state_[8];
    std::uint8_t buffer_[64];
    std::size_t buffered_{0};
    std::uint64_t total_bytes_{0};
};

// HMAC-SHA-256 with the key schedule computed once: the inner and outer padded-key blocks are
// absorbed at set_key() time, so each MAC costs only the message blocks plus two finalizations.
class HmacSha256 {
public:
    // A default-constructed instance is a valid HMAC with an empty key.
    HmacSha256() { set_key({}); }
    explicit HmacSha256(std::span<const std::uint8_t> key) { set_key(key); }
    HmacSha256(const HmacSha256&) = default;
    HmacSha256(HmacSha256&& other) noexcept;
    HmacSha256& operator=(const HmacSha256& other);
    HmacSha256& operator=(HmacSha256&& other) noexcept;
    ~HmacSha256();  // wipes the key schedule
    void set_key(std::span<const std::uint8_t> key);

    Digest256 compute(std::initializer_list<std::span<const std::uint8_t>> parts) const;
    Digest256 compute(std::span<const std::uint8_t> message) const { return compute({message}); }

    static Digest256 mac(std::span<const std::uint8_t> key, std::span<const std::uint8_t> message);

private:
    Sha256 inner_;  // state after absorbing key ^ ipad
    Sha256 outer_;  // state after absorbing key ^ opad
};

// Equality without early exit: the running time does not depend on where the inputs differ.
// A zero-length comparison succeeds (and permits null pointers); non-zero comparisons require
// both pointers to reference at least length readable bytes. Null pointers are rejected.
bool constant_time_equal(const std::uint8_t* a, const std::uint8_t* b, std::size_t length);
inline bool constant_time_equal(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) {
    return a.size() == b.size() && constant_time_equal(a.data(), b.data(), a.size());
}

// Overwrites memory in a way the optimizer may not remove (for key material).
void secure_zero(void* data, std::size_t length);

// Source of random bytes for secrets and keys. A zero-length request succeeds (even with out == nullptr);
// a non-zero request with out == nullptr fails. It returns false when no secure randomness could be
// obtained; callers must then refuse to create keys (never fall back to something weaker).
//
// The default draws straight from the operating system's CSPRNG: getrandom() (Linux), BCryptGenRandom
// (Windows), arc4random_buf (macOS / BSD); only on other platforms from std::random_device (which on
// some older toolchains, e.g. old MinGW, is deterministic - hence not used where a native call exists).
// Tests and the simulator inject a deterministic source.
using RandomFn = std::function<bool(std::uint8_t* out, std::size_t length)>;
[[nodiscard]] bool os_random(std::uint8_t* out, std::size_t length);
RandomFn default_random();
// Deterministic, NOT secure: for reproducible simulations and tests only.
RandomFn deterministic_random(std::uint64_t seed);

// Converts a NUL-terminated string; a null pointer is treated as an empty string.
std::vector<std::uint8_t> to_bytes(const char* text);

} // namespace dwe::core
