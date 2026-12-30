#pragma once

#include "dwe/world/FileStorePathSafety.h"
#include "dwe/world/FileRegionHandoffJournalGenerationGarbageCollection.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace dwe::world {

enum class RegionHandoffJournalGenerationInventoryResult : std::uint8_t {
    Loaded, InvalidDirectory, InvalidCandidate, TooManyCandidates, IoError
};

namespace region_handoff_journal_generation_inventory_detail {

inline bool parse_generation(std::string_view name, std::string_view prefix,
                             std::string_view suffix, std::uint64_t& generation) {
    if (name.size() <= prefix.size() + suffix.size() ||
        name.substr(0, prefix.size()) != prefix ||
        name.substr(name.size() - suffix.size()) != suffix)
        return false;
    const auto digits = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    if (digits.empty() || (digits.size() > 1 && digits.front() == '0')) return false;
    std::uint64_t value = 0;
    const auto result = std::from_chars(digits.data(), digits.data() + digits.size(), value);
    if (result.ec != std::errc{} || result.ptr != digits.data() + digits.size() || value == 0)
        return false;
    generation = value;
    return true;
}

inline bool has_candidate_shape(std::string_view name, std::string_view prefix,
                                std::string_view suffix) {
    return name.size() >= prefix.size() + suffix.size() &&
           name.substr(0, prefix.size()) == prefix &&
           name.substr(name.size() - suffix.size()) == suffix;
}

#ifndef _WIN32
inline RegionHandoffJournalGenerationInventoryResult enumerate_posix(
    const std::filesystem::path& directory, std::string_view prefix, std::string_view suffix,
    std::size_t maximum, std::vector<std::uint64_t>& out) {
    out.clear();
    const int pinned = file_store_path_detail::open_directory_without_symlinks(directory);
    if (pinned < 0) return RegionHandoffJournalGenerationInventoryResult::InvalidDirectory;
    const int duplicate = ::dup(pinned);
    if (duplicate < 0) { ::close(pinned); return RegionHandoffJournalGenerationInventoryResult::IoError; }
    DIR* stream = ::fdopendir(duplicate);
    if (!stream) { ::close(duplicate); ::close(pinned); return RegionHandoffJournalGenerationInventoryResult::IoError; }
    RegionHandoffJournalGenerationInventoryResult result = RegionHandoffJournalGenerationInventoryResult::Loaded;
    errno = 0;
    while (const auto* entry = ::readdir(stream)) {
        const std::string_view name(entry->d_name);
        if (!has_candidate_shape(name, prefix, suffix)) continue;
        std::uint64_t generation = 0;
        if (!parse_generation(name, prefix, suffix, generation)) {
            result = RegionHandoffJournalGenerationInventoryResult::InvalidCandidate;
            break;
        }
        struct stat info{};
        if (::fstatat(pinned, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
            result = RegionHandoffJournalGenerationInventoryResult::IoError;
            break;
        }
        if (!S_ISREG(info.st_mode)) {
            result = RegionHandoffJournalGenerationInventoryResult::InvalidCandidate;
            break;
        }
        if (out.size() >= maximum) {
            result = RegionHandoffJournalGenerationInventoryResult::TooManyCandidates;
            break;
        }
        out.push_back(generation);
        errno = 0;
    }
    if (result == RegionHandoffJournalGenerationInventoryResult::Loaded && errno != 0)
        result = RegionHandoffJournalGenerationInventoryResult::IoError;
    ::closedir(stream);
    ::close(pinned);
    if (result != RegionHandoffJournalGenerationInventoryResult::Loaded) out.clear();
    std::sort(out.begin(), out.end());
    if (std::adjacent_find(out.begin(), out.end()) != out.end()) {
        out.clear();
        return RegionHandoffJournalGenerationInventoryResult::InvalidCandidate;
    }
    return result;
}
#endif
} // namespace region_handoff_journal_generation_inventory_detail

// Inventory recognizes only exact immutable generation filenames. It never
// follows links, opens candidate contents, or includes temp/active/legacy files.
class FileRegionHandoffJournalGenerationInventory final {
public:
    static RegionHandoffJournalGenerationInventoryResult enumerate_checkpoints(
        const std::filesystem::path& directory, std::size_t maximum,
        std::vector<std::uint64_t>& out) {
#ifdef _WIN32
        return enumerate_windows(directory, "checkpoint-", ".dwhc", maximum, out);
#else
        return region_handoff_journal_generation_inventory_detail::enumerate_posix(
            directory, "checkpoint-", ".dwhc", maximum, out);
#endif
    }

    static RegionHandoffJournalGenerationInventoryResult enumerate_log_segments(
        const std::filesystem::path& directory, std::size_t maximum,
        std::vector<std::uint64_t>& out) {
#ifdef _WIN32
        return enumerate_windows(directory, "log-segment-", ".dwhl", maximum, out);
#else
        return region_handoff_journal_generation_inventory_detail::enumerate_posix(
            directory, "log-segment-", ".dwhl", maximum, out);
#endif
    }

private:
#ifdef _WIN32
    static RegionHandoffJournalGenerationInventoryResult enumerate_windows(
        const std::filesystem::path& directory, std::string_view prefix,
        std::string_view suffix, std::size_t maximum, std::vector<std::uint64_t>& out) {
        out.clear();
        std::error_code error;
        const auto status = std::filesystem::symlink_status(directory, error);
        if (error || !std::filesystem::is_directory(status) ||
            std::filesystem::is_symlink(status))
            return RegionHandoffJournalGenerationInventoryResult::InvalidDirectory;
        std::filesystem::directory_iterator it(directory, error), end;
        if (error) return RegionHandoffJournalGenerationInventoryResult::IoError;
        for (; it != end; it.increment(error)) {
            if (error) { out.clear(); return RegionHandoffJournalGenerationInventoryResult::IoError; }
            const auto name = it->path().filename().string();
            if (!region_handoff_journal_generation_inventory_detail::has_candidate_shape(name, prefix, suffix))
                continue;
            std::uint64_t generation = 0;
            if (!region_handoff_journal_generation_inventory_detail::parse_generation(name, prefix, suffix, generation)) {
                out.clear(); return RegionHandoffJournalGenerationInventoryResult::InvalidCandidate;
            }
            const auto entry_status = it->symlink_status(error);
            if (error || std::filesystem::is_symlink(entry_status) ||
                !std::filesystem::is_regular_file(entry_status)) {
                out.clear(); return RegionHandoffJournalGenerationInventoryResult::InvalidCandidate;
            }
            if (out.size() >= maximum) {
                out.clear(); return RegionHandoffJournalGenerationInventoryResult::TooManyCandidates;
            }
            out.push_back(generation);
        }
        std::sort(out.begin(), out.end());
        if (std::adjacent_find(out.begin(), out.end()) != out.end()) {
            out.clear(); return RegionHandoffJournalGenerationInventoryResult::InvalidCandidate;
        }
        return RegionHandoffJournalGenerationInventoryResult::Loaded;
    }
#endif
};

} // namespace dwe::world
