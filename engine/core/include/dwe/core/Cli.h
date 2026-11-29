#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace dwe::core {

// Strict number parsing for command-line arguments: digits only, no sign, no leading space,
// no trailing characters, range-checked. (A bare strtoul + cast would silently turn "70000" into
// a different port and "abc" into 0.)
inline std::optional<std::uint64_t> parse_unsigned(const char* text, std::uint64_t min, std::uint64_t max) {
    if (text == nullptr || *text < '0' || *text > '9') return std::nullopt;
    char* end = nullptr;
    errno = 0;
    const unsigned long long value = std::strtoull(text, &end, 10);
    if (errno == ERANGE || *end != '\0' || value < min || value > max) return std::nullopt;
    return static_cast<std::uint64_t>(value);
}

inline std::optional<std::uint16_t> parse_port(const char* text) {
    const auto value = parse_unsigned(text, 1, 65535);
    if (!value) return std::nullopt;
    return static_cast<std::uint16_t>(*value);
}

// Decimal number such as "0.25" or "30"; no sign, no exponent.
inline std::optional<double> parse_fraction(const char* text, double min, double max) {
    if (text == nullptr || *text < '0' || *text > '9') return std::nullopt;
    for (const char* p = text; *p; ++p) {
        if ((*p < '0' || *p > '9') && *p != '.') return std::nullopt;
    }
    char* end = nullptr;
    errno = 0;
    const double value = std::strtod(text, &end);
    if (errno == ERANGE || *end != '\0' || !(value >= min && value <= max)) return std::nullopt;
    return value;
}

// Even-length hexadecimal text (upper or lower case, no prefix, no separators) -> bytes.
inline std::optional<std::vector<std::uint8_t>> parse_hex(const char* text, std::size_t min_bytes = 0, std::size_t max_bytes = 1 << 20) {
    if (text == nullptr) return std::nullopt;
    std::string s(text);
    if (s.size() % 2 != 0 || s.size() / 2 < min_bytes || s.size() / 2 > max_bytes) return std::nullopt;
    std::vector<std::uint8_t> out;
    out.reserve(s.size() / 2);
    const auto digit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < s.size(); i += 2) {
        const int hi = digit(s[i]), lo = digit(s[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<std::uint8_t>(hi * 16 + lo));
    }
    return out;
}

inline std::string to_hex(const std::vector<std::uint8_t>& bytes) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const auto b : bytes) { out += digits[b >> 4]; out += digits[b & 15]; }
    return out;
}

} // namespace dwe::core
