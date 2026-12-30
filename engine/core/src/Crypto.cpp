#include "dwe/core/Crypto.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#ifdef _MSC_VER
#pragma comment(lib, "bcrypt.lib")
#endif
#elif defined(__linux__)
#include <cerrno>
#include <sys/random.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <stdlib.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>

namespace dwe::core {

namespace {
// Generated from the definition in FIPS 180-4 (fractional parts of the cube roots of the first 64 primes).
constexpr std::uint32_t kRoundConstants[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};
// Fractional parts of the square roots of the first 8 primes.
constexpr std::uint32_t kInitialState[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
};

inline std::uint32_t rotr(std::uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }
inline std::uint32_t load_be32(const std::uint8_t* p) {
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | std::uint32_t{p[3]};
}
inline void store_be32(std::uint8_t* p, std::uint32_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 24);
    p[1] = static_cast<std::uint8_t>(v >> 16);
    p[2] = static_cast<std::uint8_t>(v >> 8);
    p[3] = static_cast<std::uint8_t>(v);
}
} // namespace

void Sha256::reset() {
    std::memcpy(state_, kInitialState, sizeof(state_));
    secure_zero(buffer_, sizeof(buffer_));
    buffered_ = 0;
    total_bytes_ = 0;
}

void Sha256::compress(const std::uint8_t* block) {
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = load_be32(block + 4 * i);
    for (int i = 16; i < 64; ++i) {
        const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    std::uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
    for (int i = 0; i < 64; ++i) {
        const std::uint32_t big_s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        const std::uint32_t ch = (e & f) ^ (~e & g);
        const std::uint32_t t1 = h + big_s1 + ch + kRoundConstants[i] + w[i];
        const std::uint32_t big_s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t t2 = big_s0 + maj;
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
    state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;

    // The message schedule and working variables can contain key-derived data during HMAC.
    // Clear them explicitly rather than leaving them in the stack frame.
    secure_zero(w, sizeof(w));
    secure_zero(&a, sizeof(a));
    secure_zero(&b, sizeof(b));
    secure_zero(&c, sizeof(c));
    secure_zero(&d, sizeof(d));
    secure_zero(&e, sizeof(e));
    secure_zero(&f, sizeof(f));
    secure_zero(&g, sizeof(g));
    secure_zero(&h, sizeof(h));
}

void Sha256::update(const std::uint8_t* data, std::size_t length) {
    if (length == 0) return;
    total_bytes_ += length;
    if (buffered_ > 0) {
        const std::size_t take = std::min<std::size_t>(64 - buffered_, length);
        std::memcpy(buffer_ + buffered_, data, take);
        buffered_ += take;
        data += take;
        length -= take;
        if (buffered_ < 64) return;
        compress(buffer_);
        buffered_ = 0;
    }
    while (length >= 64) {
        compress(data);
        data += 64;
        length -= 64;
    }
    if (length > 0) {
        std::memcpy(buffer_, data, length);
        buffered_ = length;
    }
}

Digest256 Sha256::finish() {
    const std::uint64_t bit_length = total_bytes_ * 8;
    const std::uint8_t one = 0x80;
    update(&one, 1);
    const std::uint8_t zero = 0;
    while (buffered_ != 56) update(&zero, 1);
    std::uint8_t length_be[8];
    for (int i = 0; i < 8; ++i) length_be[i] = static_cast<std::uint8_t>(bit_length >> (56 - 8 * i));
    update(length_be, 8);  // completes the final block
    secure_zero(length_be, sizeof(length_be));
    Digest256 out;
    for (int i = 0; i < 8; ++i) store_be32(out.data() + 4 * i, state_[i]);
    wipe();
    return out;
}

void Sha256::wipe() {
    secure_zero(state_, sizeof(state_));
    secure_zero(buffer_, sizeof(buffer_));
    // Plain assignments right before the end of an object's lifetime may be optimized away; these are not.
    secure_zero(&buffered_, sizeof(buffered_));
    secure_zero(&total_bytes_, sizeof(total_bytes_));
}

Digest256 Sha256::hash(std::span<const std::uint8_t> data) {
    Sha256 s;
    s.update(data);
    return s.finish();
}

void HmacSha256::set_key(std::span<const std::uint8_t> key) {
    std::uint8_t block[64] = {};
    if (key.size() > 64) {
        Digest256 digest{};
        Sha256 hash;
        hash.update(key);
        digest = hash.finish();
        hash.wipe();
        std::memcpy(block, digest.data(), digest.size());
        secure_zero(digest.data(), digest.size());
    } else if (!key.empty()) {
        std::memcpy(block, key.data(), key.size());
    }
    std::uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) {
        ipad[i] = static_cast<std::uint8_t>(block[i] ^ 0x36);
        opad[i] = static_cast<std::uint8_t>(block[i] ^ 0x5c);
    }
    // Re-keying an existing object must erase the previous key-derived schedule first.
    inner_.wipe();
    outer_.wipe();
    inner_.reset();
    inner_.update(ipad, 64);
    outer_.reset();
    outer_.update(opad, 64);
    secure_zero(block, sizeof(block));
    secure_zero(ipad, sizeof(ipad));
    secure_zero(opad, sizeof(opad));
}

HmacSha256::HmacSha256(HmacSha256&& other) noexcept
    : inner_(other.inner_), outer_(other.outer_) {
    other.inner_.wipe();
    other.outer_.wipe();
}

HmacSha256& HmacSha256::operator=(const HmacSha256& other) {
    if (this == &other) return *this;
    inner_.wipe();
    outer_.wipe();
    inner_ = other.inner_;
    outer_ = other.outer_;
    return *this;
}

HmacSha256& HmacSha256::operator=(HmacSha256&& other) noexcept {
    if (this == &other) return *this;
    inner_.wipe();
    outer_.wipe();
    inner_ = other.inner_;
    outer_ = other.outer_;
    other.inner_.wipe();
    other.outer_.wipe();
    return *this;
}

HmacSha256::~HmacSha256() {
    inner_.wipe();
    outer_.wipe();
}

Digest256 HmacSha256::compute(std::initializer_list<std::span<const std::uint8_t>> parts) const {
    Sha256 inner = inner_;
    for (const auto& part : parts) inner.update(part);
    Digest256 inner_digest = inner.finish();
    Sha256 outer = outer_;
    outer.update(inner_digest.data(), inner_digest.size());
    secure_zero(inner_digest.data(), inner_digest.size());
    const Digest256 result = outer.finish();
    inner.wipe();  // the working copies started from the key schedule
    outer.wipe();
    return result;
}

Digest256 HmacSha256::mac(std::span<const std::uint8_t> key, std::span<const std::uint8_t> message) {
    return HmacSha256(key).compute(message);
}

bool constant_time_equal(const std::uint8_t* a, const std::uint8_t* b, std::size_t length) {
    if (length == 0) return true;
    if (a == nullptr || b == nullptr) return false;
    std::uint8_t difference = 0;
    for (std::size_t i = 0; i < length; ++i) difference = static_cast<std::uint8_t>(difference | (a[i] ^ b[i]));
    return difference == 0;
}

void secure_zero(void* data, std::size_t length) {
    volatile std::uint8_t* p = static_cast<volatile std::uint8_t*>(data);
    for (std::size_t i = 0; i < length; ++i) p[i] = 0;
}

bool os_random(std::uint8_t* out, std::size_t length) {
    if (length == 0) return true;
    if (out == nullptr) return false;
#if defined(_WIN32)
    while (length > 0) {
        const ULONG chunk = static_cast<ULONG>(std::min<std::size_t>(length, 1u << 20));
        if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(out), chunk, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return false;
        out += chunk;
        length -= chunk;
    }
    return true;
#elif defined(__linux__)
    while (length > 0) {
        const ssize_t got = ::getrandom(out, length, 0);
        if (got < 0) {
            if (errno == EINTR) continue;
            break;  // e.g. ENOSYS on a very old kernel: try /dev/urandom below
        }
        if (got == 0) break;  // Avoid a zero-progress loop; try /dev/urandom below.
        out += got;
        length -= static_cast<std::size_t>(got);
    }
    if (length == 0) return true;
    std::FILE* urandom = std::fopen("/dev/urandom", "rb");
    if (!urandom) return false;
    const std::size_t read = std::fread(out, 1, length, urandom);
    std::fclose(urandom);
    return read == length;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(out, length);
    return true;
#else
    try {
        static thread_local std::random_device device;
        std::size_t i = 0;
        while (i < length) {
            const std::uint32_t word = device();
            for (int b = 0; b < 4 && i < length; ++b, ++i) out[i] = static_cast<std::uint8_t>(word >> (8 * b));
        }
        return true;
    } catch (...) {
        return false;
    }
#endif
}

RandomFn default_random() { return [](std::uint8_t* out, std::size_t length) { return os_random(out, length); }; }

RandomFn deterministic_random(std::uint64_t seed) {
    // splitmix64 stream; shared state so copies of the function continue the same sequence.
    auto state = std::make_shared<std::uint64_t>(seed + 0x9E3779B97F4A7C15ULL);
    return [state](std::uint8_t* out, std::size_t length) {
        if (length == 0) return true;
        if (out == nullptr) return false;
        for (std::size_t i = 0; i < length; i += 8) {
            std::uint64_t z = (*state += 0x9E3779B97F4A7C15ULL);
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
            z ^= z >> 31;
            for (std::size_t b = 0; b < 8 && i + b < length; ++b) out[i + b] = static_cast<std::uint8_t>(z >> (8 * b));
        }
        return true;
    };
}

std::vector<std::uint8_t> to_bytes(const char* text) {
    if (text == nullptr) return {};
    const std::size_t n = std::strlen(text);
    return std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text), reinterpret_cast<const std::uint8_t*>(text) + n);
}

} // namespace dwe::core
