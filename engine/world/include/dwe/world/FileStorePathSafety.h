#pragma once
#include <filesystem>
#include <stdexcept>
#include <system_error>
namespace dwe::world::file_store_path_detail {
inline void reject_symlink_components(const std::filesystem::path& input) {
    if (input.empty()) throw std::invalid_argument("empty file-store directory path");
    const auto absolute = std::filesystem::absolute(input).lexically_normal();
    auto current = absolute.root_path();
    for (const auto& component : absolute.relative_path()) {
        current /= component;
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(current, ec);
        if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) continue;
        if (ec) throw std::runtime_error("cannot inspect file-store directory path");
        if (std::filesystem::is_symlink(status))
            throw std::runtime_error("file-store directory path contains a symbolic link");
    }
}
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
