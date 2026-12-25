#include "dwe/core/SecretFile.h"

#include "dwe/core/Cli.h"
#include "dwe/core/Crypto.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iterator>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <filesystem>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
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
    if (min_bytes > 4096) {
        secure_zero(text.data(), text.size());
        if (error) *error = origin + " minimum secret length exceeds the 4096-byte maximum";
        return std::nullopt;
    }
    std::string cleaned = trimmed(text);
    secure_zero(text.data(), text.size());
    const bool contains_null = cleaned.find('\0') != std::string::npos;
    std::optional<std::vector<std::uint8_t>> bytes;
    if (!contains_null && cleaned.size() % 2 == 0 && cleaned.size() / 2 >= min_bytes && cleaned.size() / 2 <= 4096) {
        const auto digit = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        std::vector<std::uint8_t> parsed;
        parsed.reserve(cleaned.size() / 2);
        bool valid = true;
        for (std::size_t i = 0; i < cleaned.size(); i += 2) {
            const int high = digit(cleaned[i]);
            const int low = digit(cleaned[i + 1]);
            if (high < 0 || low < 0) {
                valid = false;
                break;
            }
            parsed.push_back(static_cast<std::uint8_t>(high * 16 + low));
        }
        if (valid) bytes = std::move(parsed);
        else secure_zero(parsed.data(), parsed.size());
    }
    secure_zero(cleaned.data(), cleaned.size());
    if (contains_null) {
        if (error) *error = origin + " contains an embedded null byte";
        return std::nullopt;
    }
    if (!bytes) {
        if (error) *error = origin + " must contain a hexadecimal secret of at least " + std::to_string(min_bytes) + " bytes (" +
                            std::to_string(min_bytes * 2) + " hex digits)";
        return std::nullopt;
    }
    return bytes;
}
} // namespace

std::optional<std::vector<std::uint8_t>> load_secret_file(const std::string& path, std::size_t min_bytes, std::string* error) {
    if (error) error->clear();
    if (path.find('\0') != std::string::npos) {
        if (error) *error = "secret file path contains an embedded null byte";
        return std::nullopt;
    }
    constexpr std::size_t max_line_bytes = 16 * 1024;
    std::string line;
    char buffer[512];
    bool ok = true, complete = false;
#ifndef _WIN32
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (error) *error = "cannot read secret file '" + path + "'";
        return std::nullopt;
    }
    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        ::close(fd);
        if (error) *error = "'" + path + "' is not a regular file";
        return std::nullopt;
    }
    if ((info.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
        ::close(fd);
        if (error) *error = "secret file '" + path + "' is accessible by group or others; restrict it (chmod 600)";
        return std::nullopt;
    }
    while (!complete && ok) {
        const auto count = ::read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) { ok = false; break; }
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        const auto newline = std::find(buffer, buffer + amount, '\n');
        const auto take = static_cast<std::size_t>(newline - buffer);
        if (take > max_line_bytes - line.size()) { ok = false; break; }
        line.append(buffer, take);
        complete = newline != buffer + amount;
    }
    const bool closed = ::close(fd) == 0;
#else
    const std::filesystem::path native_path(path);
    HANDLE file = ::CreateFileW(native_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (error) *error = "cannot read secret file '" + path + "'";
        return std::nullopt;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    if (!::GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
        ::GetFileType(file) != FILE_TYPE_DISK ||
        (attributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        ::CloseHandle(file);
        if (error) *error = "'" + path + "' is not a regular file";
        return std::nullopt;
    }
    while (!complete && ok) {
        DWORD count = 0;
        if (!::ReadFile(file, buffer, static_cast<DWORD>(sizeof(buffer)), &count, nullptr)) { ok = false; break; }
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        const auto newline = std::find(buffer, buffer + amount, '\n');
        const auto take = static_cast<std::size_t>(newline - buffer);
        if (take > max_line_bytes - line.size()) { ok = false; break; }
        line.append(buffer, take);
        complete = newline != buffer + amount;
    }
    const bool closed = ::CloseHandle(file) != 0;
#endif
    secure_zero(buffer, sizeof(buffer));
    if (!ok || !closed) {
        secure_zero(line.data(), line.size());
        if (error) *error = "cannot read secret file '" + path + "'";
        return std::nullopt;
    }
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
