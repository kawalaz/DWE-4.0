#include "dwe/core/SecretFile.h"

#include "dwe/core/Cli.h"
#include "dwe/core/Crypto.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#endif

namespace dwe::core {

namespace {
#ifdef _WIN32
HANDLE open_secret_file_without_reparse_parents(const std::filesystem::path& input) {
    std::error_code ec;
    const auto absolute = std::filesystem::absolute(input, ec);
    if (ec) return INVALID_HANDLE_VALUE;

    std::vector<HANDLE> directories;
    const auto parent_components = absolute.parent_path().relative_path();
    directories.reserve(static_cast<std::size_t>(std::distance(parent_components.begin(), parent_components.end())) + 1);
    const auto close_directories = [&] {
        for (const HANDLE directory : directories) ::CloseHandle(directory);
        directories.clear();
    };

    auto current = absolute.root_path();
    HANDLE root = ::CreateFileW(current.c_str(), FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                                nullptr);
    if (root == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    FILE_ATTRIBUTE_TAG_INFO root_attributes{};
    const bool valid_root =
        ::GetFileInformationByHandleEx(root, FileAttributeTagInfo, &root_attributes, sizeof(root_attributes)) &&
        ::GetFileType(root) == FILE_TYPE_DISK &&
        (root_attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
        (root_attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
    if (!valid_root) {
        ::CloseHandle(root);
        return INVALID_HANDLE_VALUE;
    }
    directories.push_back(root);

    for (const auto& component : parent_components) {
        if (component == "." || component.empty()) continue;
        if (component == "..") {
            current = current.parent_path();
            if (directories.size() > 1) {
                ::CloseHandle(directories.back());
                directories.pop_back();
            }
            continue;
        }

        current /= component;
        HANDLE directory = ::CreateFileW(current.c_str(), FILE_READ_ATTRIBUTES,
                                         FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         nullptr, OPEN_EXISTING,
                                         FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                                         nullptr);
        if (directory == INVALID_HANDLE_VALUE) {
            close_directories();
            return INVALID_HANDLE_VALUE;
        }
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        const bool valid =
            ::GetFileInformationByHandleEx(directory, FileAttributeTagInfo, &attributes, sizeof(attributes)) &&
            ::GetFileType(directory) == FILE_TYPE_DISK &&
            (attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
            (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
        if (!valid) {
            ::CloseHandle(directory);
            close_directories();
            return INVALID_HANDLE_VALUE;
        }
        directories.push_back(directory);
    }

    // Keep every validated ancestor open without FILE_SHARE_DELETE until the
    // final file handle is acquired, preventing concurrent parent renames
    // from redirecting this path-based open between validation and use.
    HANDLE file = ::CreateFileW(absolute.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    close_directories();
    return file;
}
#else
int open_directory_without_symlinks(const std::filesystem::path& input) {
    if (input.empty()) { errno = EINVAL; return -1; }
    std::error_code ec;
    const auto absolute = std::filesystem::absolute(input, ec);
    if (ec) { errno = ec.value(); return -1; }
    int current_fd = ::open(absolute.root_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (current_fd < 0) return -1;
    for (const auto& component : absolute.relative_path()) {
        if (component == ".") continue;
        const int next_fd = ::openat(current_fd, component.c_str(),
                                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next_fd < 0) {
            const int saved_errno = errno;
            ::close(current_fd);
            errno = saved_errno;
            return -1;
        }
        ::close(current_fd);
        current_fd = next_fd;
    }
    return current_fd;
}
#endif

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
    const std::filesystem::path native_path(path);
    const auto parent_path = native_path.parent_path().empty() ? std::filesystem::path(".") : native_path.parent_path();
    const auto file_name = native_path.filename().empty() ? std::filesystem::path(".") : native_path.filename();
    const int directory_fd = open_directory_without_symlinks(parent_path);
    if (directory_fd < 0) {
        if (error) *error = "cannot read secret file '" + path + "'";
        return std::nullopt;
    }
    const int fd = ::openat(directory_fd, file_name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    const int open_errno = errno;
    ::close(directory_fd);
    errno = open_errno;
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
    const auto permissions = info.st_mode & 07777;
    if (permissions != 0600 && permissions != 0400) {
        ::close(fd);
        if (error) *error = "secret file '" + path + "' must have permissions 0600 or 0400";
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
    const auto parent_path = native_path.parent_path().empty() ? std::filesystem::path(L".") : native_path.parent_path();
    HANDLE file = open_secret_file_without_reparse_parents(native_path);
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
    if (variable == nullptr || variable[0] == '\0') {
        if (error) *error = "environment variable name is empty";
        return std::nullopt;
    }
    for (const char* character = variable; *character != '\0'; ++character) {
        if (*character == '=') {
            if (error) *error = "environment variable name contains '='";
            return std::nullopt;
        }
    }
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
