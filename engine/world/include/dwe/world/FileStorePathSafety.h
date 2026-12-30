#pragma once
#include <filesystem>
#include <stdexcept>
#include <system_error>
#ifndef _WIN32
#include <cerrno>
#endif
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif
namespace dwe::world::file_store_path_detail {
inline void reject_symlink_components(const std::filesystem::path& input) {
    if (input.empty()) throw std::invalid_argument("empty file-store directory path");
    // Do not lexically normalize before checking: a symlink followed by ".."
    // is resolved by the filesystem before the parent traversal, so early
    // normalization could erase the symlink component from the inspected path.
    // std::filesystem::absolute may lexically collapse `link/..` on Windows.
    // Preserve the caller's components so the link is inspected before `..`.
    const auto absolute = input.is_absolute() ? input : std::filesystem::current_path() / input;
    auto current = absolute.root_path();
    for (const auto& component : absolute.relative_path()) {
        if (component == ".") continue;
        if (component == "..") {
            current = (current / component).lexically_normal();
            continue;
        }
        current /= component;
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(current, ec);
        if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) continue;
        if (ec) throw std::runtime_error("cannot inspect file-store directory path");
        if (std::filesystem::is_symlink(status))
            throw std::runtime_error("file-store directory path contains a symbolic link");
    }
}
#ifndef _WIN32
// Pin a directory by walking from the filesystem root without following links.
inline int open_directory_without_symlinks(const std::filesystem::path& input) {
    if (input.empty()) { errno = EINVAL; return -1; }
    // Keep `..` components intact so each preceding component is opened and checked first.
    const auto absolute = input.is_absolute() ? input : std::filesystem::current_path() / input;
    int current_fd = ::open(absolute.root_path().c_str(),
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (current_fd < 0) return -1;
    for (const auto& component : absolute.relative_path()) {
        if (component == ".") continue;
        const int next_fd = ::openat(current_fd, component.c_str(),
                                     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next_fd < 0) {
            const int error = errno;
            ::close(current_fd);
            errno = error;
            return -1;
        }
        ::close(current_fd);
        current_fd = next_fd;
    }
    return current_fd;
}
#endif
inline void ensure_directory_tree_without_symlinks(const std::filesystem::path& directory) {
    reject_symlink_components(directory);
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) throw std::runtime_error("cannot create file-store directory tree");
    reject_symlink_components(directory);
    const auto status = std::filesystem::symlink_status(directory, ec);
    if (ec || !std::filesystem::is_directory(status))
        throw std::runtime_error("file-store path is not a directory");
}
} // namespace dwe::world::file_store_path_detail
