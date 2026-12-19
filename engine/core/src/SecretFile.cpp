#include "dwe/core/SecretFile.h"

#include "dwe/core/Cli.h"
#include "dwe/core/Crypto.h"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iterator>

#ifndef _WIN32
#include <sys/stat.h>
#include <utility>
#endif

namespace dwe::core {

namespace {
std::string trimmed(const std::string& text) {
    std::size_t begin = 0, end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

std::optional<std::vector<std::uint8_t>> parse_secret(std::string text, std::size_t min_bytes, const std::string& origin,
                                                      std::string* error) {
    std::string cleaned = trimmed(text);
    secure_zero(text.data(), text.size());
    const auto bytes = parse_hex(cleaned.c_str(), min_bytes, 4096);
    secure_zero(cleaned.data(), cleaned.size());
    if (!bytes) {
        if (error) *error = origin + " must contain a hexadecimal secret of at least " + std::to_string(min_bytes) + " bytes (" +
                            std::to_string(min_bytes * 2) + " hex digits)";
        return std::nullopt;
    }
    return bytes;
}
} // namespace

std::optional<std::vector<std::uint8_t>> load_secret_file(const std::string& path, std::size_t min_bytes, std::string* error) {
#ifndef _WIN32
    struct stat info {};
    if (::stat(path.c_str(), &info) != 0) {
        if (error) *error = "cannot read secret file '" + path + "'";
        return std::nullopt;
    }
    if (!S_ISREG(info.st_mode)) {
        if (error) *error = "'" + path + "' is not a regular file";
        return std::nullopt;
    }
    if ((info.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        if (error) *error = "secret file '" + path + "' is accessible by group or others; restrict it (chmod 600)";
        return std::nullopt;
    }
#endif
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        if (error) *error = "cannot read secret file '" + path + "'";
        return std::nullopt;
    }
    std::string line;
    std::getline(file, line);
    return parse_secret(std::move(line), min_bytes, "secret file '" + path + "'", error);
}

std::optional<std::vector<std::uint8_t>> secret_from_environment(const char* variable, std::size_t min_bytes, std::string* error) {
    if (error) error->clear();
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
    const char* value = std::getenv(variable);
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    if (value == nullptr) return std::nullopt;
    return parse_secret(value, min_bytes, std::string("environment variable ") + variable, error);
}

} // namespace dwe::core
