#pragma once

#include "dwe/world/RegionHandoffJournalManifest.h"
#include "dwe/world/FileRegionHandoffJournalCoordinationLock.h"
#include "dwe/world/FileRegionHandoffJournalLoadResult.h"
#include "dwe/world/FileStorePathSafety.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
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
#include <sys/types.h>
#include <unistd.h>
#endif

namespace dwe::world {

enum class RegionHandoffJournalManifestStoreResult : std::uint8_t {
    Durable, AlreadyCurrent, InvalidManifest, StaleGeneration, LockNotHeld, IoError, Indeterminate
};

enum class RegionHandoffJournalManifestMaintenanceLoadResult : std::uint8_t {
    Loaded, MissingActive, InvalidData, LockNotHeld, IoError
};

// Publishes the active manifest only after preserving the previous active bytes.
// This primitive does not coordinate with journal appends or validate referenced
// checkpoint/log files; callers must hold the journal-wide writer/recovery lock.
class FileRegionHandoffJournalManifestStore final {
public:
    explicit FileRegionHandoffJournalManifestStore(std::filesystem::path directory)
        : directory_(std::move(directory)) {
        if (directory_.empty())
            throw std::invalid_argument("invalid manifest store directory");
        file_store_path_detail::ensure_directory_tree_without_symlinks(directory_);
#ifndef _WIN32
        directory_fd_ = file_store_path_detail::open_directory_without_symlinks(directory_);
        if (directory_fd_ < 0)
            throw std::runtime_error("cannot securely open manifest directory");
#endif
    }

    ~FileRegionHandoffJournalManifestStore() {
#ifndef _WIN32
        if (directory_fd_ >= 0) ::close(directory_fd_);
#endif
    }

    RegionHandoffJournalManifestStoreResult publish(
        const RegionHandoffJournalManifest& manifest,
        const FileRegionHandoffJournalCoordinationLock& coordination_lock) const {
        if (!coordination_lock.owns_lock())
            return RegionHandoffJournalManifestStoreResult::LockNotHeld;
#ifndef _WIN32
        if (!directory_is_linked())
            return RegionHandoffJournalManifestStoreResult::IoError;
#endif
        auto encoded = RegionHandoffJournalManifestCodec::encode(manifest);
        if (!encoded) return RegionHandoffJournalManifestStoreResult::InvalidManifest;

        std::lock_guard lock(mutex_);
        const auto active = active_path();
        const auto previous = previous_path();
        std::vector<std::uint8_t> current;
        const auto active_result = read_bytes(active, current);
        if (active_result == FileRegionHandoffJournalLoadResult::IoError)
            return RegionHandoffJournalManifestStoreResult::Indeterminate;
        if (active_result == FileRegionHandoffJournalLoadResult::Loaded) {
            RegionHandoffJournalManifest decoded;
            if (!RegionHandoffJournalManifestCodec::decode(current, decoded)) {
                std::vector<std::uint8_t> previous_bytes;
                const auto previous_result = read_bytes(previous, previous_bytes);
                if (previous_result == FileRegionHandoffJournalLoadResult::IoError)
                    return RegionHandoffJournalManifestStoreResult::Indeterminate;
                if (previous_result == FileRegionHandoffJournalLoadResult::InvalidData)
                    return RegionHandoffJournalManifestStoreResult::InvalidManifest;
                if (previous_result == FileRegionHandoffJournalLoadResult::Loaded) {
                    RegionHandoffJournalManifest previous_decoded;
                    if (!RegionHandoffJournalManifestCodec::decode(previous_bytes, previous_decoded))
                        return RegionHandoffJournalManifestStoreResult::InvalidManifest;
                    if (manifest.generation <= previous_decoded.generation)
                        return RegionHandoffJournalManifestStoreResult::StaleGeneration;
                }
                const auto repaired = atomic_replace(active, *encoded);
                if (repaired == WriteResult::Durable)
                    return RegionHandoffJournalManifestStoreResult::Durable;
                return repaired == WriteResult::IoError
                    ? RegionHandoffJournalManifestStoreResult::IoError
                    : RegionHandoffJournalManifestStoreResult::Indeterminate;
            }
            if (current == *encoded)
                return RegionHandoffJournalManifestStoreResult::AlreadyCurrent;
            if (manifest.generation <= decoded.generation)
                return RegionHandoffJournalManifestStoreResult::StaleGeneration;
            const auto backup = atomic_replace(previous, current);
            if (backup != WriteResult::Durable)
                return backup == WriteResult::IoError
                    ? RegionHandoffJournalManifestStoreResult::IoError
                    : RegionHandoffJournalManifestStoreResult::Indeterminate;
        } else if (active_result == FileRegionHandoffJournalLoadResult::InvalidData ||
                   active_result == FileRegionHandoffJournalLoadResult::Missing) {
            std::vector<std::uint8_t> previous_bytes;
            const auto previous_result = read_bytes(previous, previous_bytes);
            if (previous_result == FileRegionHandoffJournalLoadResult::IoError)
                return RegionHandoffJournalManifestStoreResult::Indeterminate;
            if (previous_result == FileRegionHandoffJournalLoadResult::InvalidData)
                return RegionHandoffJournalManifestStoreResult::InvalidManifest;
            if (previous_result == FileRegionHandoffJournalLoadResult::Loaded) {
                RegionHandoffJournalManifest previous_decoded;
                if (!RegionHandoffJournalManifestCodec::decode(previous_bytes, previous_decoded))
                    return RegionHandoffJournalManifestStoreResult::InvalidManifest;
                if (manifest.generation <= previous_decoded.generation)
                    return RegionHandoffJournalManifestStoreResult::StaleGeneration;
            }
            const auto repaired = atomic_replace(active, *encoded);
            if (repaired == WriteResult::Durable)
                return RegionHandoffJournalManifestStoreResult::Durable;
            return repaired == WriteResult::IoError
                ? RegionHandoffJournalManifestStoreResult::IoError
                : RegionHandoffJournalManifestStoreResult::Indeterminate;
        }

        const auto result = atomic_replace(active, *encoded);
        if (result == WriteResult::Durable)
            return RegionHandoffJournalManifestStoreResult::Durable;
        return result == WriteResult::IoError
            ? RegionHandoffJournalManifestStoreResult::IoError
            : RegionHandoffJournalManifestStoreResult::Indeterminate;
    }

    // Returns valid candidates in recovery order: active first, previous second.
    // Verifiably invalid candidates are skipped; an I/O error is never treated as corruption.
    FileRegionHandoffJournalLoadResult load_candidates_result(
        std::vector<RegionHandoffJournalManifest>& out,
        std::size_t* active_candidate_count = nullptr) const {
#ifndef _WIN32
        if (!directory_is_linked()) {
            out.clear();
            if (active_candidate_count) *active_candidate_count = 0;
            return FileRegionHandoffJournalLoadResult::IoError;
        }
#endif
        std::lock_guard lock(mutex_);
        std::vector<RegionHandoffJournalManifest> candidates;
        std::size_t valid_active_candidates = 0;
        bool saw_invalid = false;
        for (std::size_t path_index = 0; path_index < 2; ++path_index) {
            const auto path = path_index == 0 ? active_path() : previous_path();
            std::vector<std::uint8_t> bytes;
            const auto read_result = read_bytes(path, bytes);
            if (read_result == FileRegionHandoffJournalLoadResult::Missing) continue;
            if (read_result == FileRegionHandoffJournalLoadResult::IoError) {
                out.clear();
                if (active_candidate_count) *active_candidate_count = 0;
                return FileRegionHandoffJournalLoadResult::IoError;
            }
            if (read_result == FileRegionHandoffJournalLoadResult::InvalidData) {
                saw_invalid = true;
                continue;
            }
            RegionHandoffJournalManifest decoded;
            if (RegionHandoffJournalManifestCodec::decode(bytes, decoded)) {
                candidates.push_back(decoded);
                if (path_index == 0) ++valid_active_candidates;
            } else {
                saw_invalid = true;
            }
        }
        out = std::move(candidates);
        if (active_candidate_count) *active_candidate_count = valid_active_candidates;
        if (!out.empty()) return FileRegionHandoffJournalLoadResult::Loaded;
        return saw_invalid ? FileRegionHandoffJournalLoadResult::InvalidData
                           : FileRegionHandoffJournalLoadResult::Missing;
    }

    bool load_candidates(std::vector<RegionHandoffJournalManifest>& out) const {
        return load_candidates_result(out) == FileRegionHandoffJournalLoadResult::Loaded;
    }

    // Strict snapshot for destructive maintenance. Unlike recovery candidate
    // loading, this never skips a malformed manifest or falls back to previous:
    // GC must prove both retained roots are understood before deleting anything.
    RegionHandoffJournalManifestMaintenanceLoadResult load_for_maintenance(
        std::optional<RegionHandoffJournalManifest>& active,
        std::optional<RegionHandoffJournalManifest>& previous,
        const FileRegionHandoffJournalCoordinationLock& coordination_lock) const {
        active.reset();
        previous.reset();
        auto local_transaction = coordination_lock.acquire_local_transaction();
        if (!coordination_lock.owns_lock())
            return RegionHandoffJournalManifestMaintenanceLoadResult::LockNotHeld;
#ifndef _WIN32
        if (!directory_is_linked())
            return RegionHandoffJournalManifestMaintenanceLoadResult::IoError;
#endif
        std::lock_guard lock(mutex_);
        std::vector<std::uint8_t> bytes;
        auto result = read_bytes(active_path(), bytes);
        if (result == FileRegionHandoffJournalLoadResult::Missing)
            return RegionHandoffJournalManifestMaintenanceLoadResult::MissingActive;
        if (result == FileRegionHandoffJournalLoadResult::IoError)
            return RegionHandoffJournalManifestMaintenanceLoadResult::IoError;
        if (result != FileRegionHandoffJournalLoadResult::Loaded)
            return RegionHandoffJournalManifestMaintenanceLoadResult::InvalidData;
        RegionHandoffJournalManifest decoded_active;
        if (!RegionHandoffJournalManifestCodec::decode(bytes, decoded_active))
            return RegionHandoffJournalManifestMaintenanceLoadResult::InvalidData;

        bytes.clear();
        result = read_bytes(previous_path(), bytes);
        if (result == FileRegionHandoffJournalLoadResult::IoError)
            return RegionHandoffJournalManifestMaintenanceLoadResult::IoError;
        if (result == FileRegionHandoffJournalLoadResult::InvalidData)
            return RegionHandoffJournalManifestMaintenanceLoadResult::InvalidData;
        std::optional<RegionHandoffJournalManifest> decoded_previous;
        if (result == FileRegionHandoffJournalLoadResult::Loaded) {
            RegionHandoffJournalManifest value;
            if (!RegionHandoffJournalManifestCodec::decode(bytes, value) ||
                value.generation >= decoded_active.generation)
                return RegionHandoffJournalManifestMaintenanceLoadResult::InvalidData;
            decoded_previous = value;
        }
        active = decoded_active;
        previous = std::move(decoded_previous);
        return RegionHandoffJournalManifestMaintenanceLoadResult::Loaded;
    }

private:
#ifndef _WIN32
    bool directory_is_linked() const noexcept {
        struct stat directory_info{};
        return directory_fd_ >= 0 && ::fstat(directory_fd_, &directory_info) == 0 &&
               S_ISDIR(directory_info.st_mode) && directory_info.st_nlink != 0;
    }
#endif
    enum class WriteResult : std::uint8_t { Durable, IoError, Indeterminate };

    std::filesystem::path active_path() const { return directory_ / "manifest.active.dwhm"; }
    std::filesystem::path previous_path() const { return directory_ / "manifest.previous.dwhm"; }

    FileRegionHandoffJournalLoadResult read_bytes(
        const std::filesystem::path& path, std::vector<std::uint8_t>& out) const {
        std::vector<std::uint8_t> bytes(64);
#ifdef _WIN32
        std::error_code status_error;
        const auto status = std::filesystem::symlink_status(path, status_error);
        if (status_error) {
            if (status_error == std::errc::no_such_file_or_directory) return FileRegionHandoffJournalLoadResult::Missing;
            return FileRegionHandoffJournalLoadResult::IoError;
        }
        if (!std::filesystem::exists(status)) return FileRegionHandoffJournalLoadResult::Missing;
        if (!std::filesystem::is_regular_file(status)) return FileRegionHandoffJournalLoadResult::IoError;
        std::error_code size_error;
        const auto size = std::filesystem::file_size(path, size_error);
        if (size_error) return FileRegionHandoffJournalLoadResult::IoError;
        if (size != 64) return FileRegionHandoffJournalLoadResult::InvalidData;
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) return FileRegionHandoffJournalLoadResult::IoError;
        FILE_ATTRIBUTE_TAG_INFO attributes{}; FILE_STANDARD_INFO standard{}; LARGE_INTEGER actual{};
        bool ok = GetFileType(file) == FILE_TYPE_DISK &&
            GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
            (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
            GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard)) != 0 &&
            !standard.Directory && GetFileSizeEx(file, &actual) != 0 && actual.QuadPart == 64;
        std::size_t offset = 0;
        while (ok && offset < bytes.size()) {
            DWORD received = 0;
            if (!ReadFile(file, bytes.data() + offset, static_cast<DWORD>(bytes.size() - offset), &received, nullptr) || received == 0) { ok = false; break; }
            offset += received;
        }
        if (!CloseHandle(file)) ok = false;
        if (!ok) return FileRegionHandoffJournalLoadResult::IoError;
#else
        const auto name = path.filename().string();
        const int fd = ::openat(directory_fd_, name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return errno == ENOENT ? FileRegionHandoffJournalLoadResult::Missing : FileRegionHandoffJournalLoadResult::IoError;
        struct stat actual{};
        if (::fstat(fd, &actual) != 0 || !S_ISREG(actual.st_mode)) {
            ::close(fd);
            return FileRegionHandoffJournalLoadResult::IoError;
        }
        if (actual.st_size != 64) {
            ::close(fd);
            return FileRegionHandoffJournalLoadResult::InvalidData;
        }
        std::size_t offset = 0;
        bool ok = true;
        while (offset < bytes.size()) {
            const auto count = ::read(fd, bytes.data() + offset, bytes.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { ok = false; break; }
            offset += static_cast<std::size_t>(count);
        }
        if (::close(fd) != 0) ok = false;
        if (!ok) return FileRegionHandoffJournalLoadResult::IoError;
#endif
        out = std::move(bytes);
        return FileRegionHandoffJournalLoadResult::Loaded;
    }

    std::filesystem::path temporary_path() const {
        static std::atomic<std::uint64_t> counter{0};
#ifdef _WIN32
        const auto process = static_cast<unsigned long long>(GetCurrentProcessId());
#else
        const auto process = static_cast<unsigned long long>(::getpid());
#endif
        const auto serial = static_cast<unsigned long long>(
            counter.fetch_add(1, std::memory_order_relaxed));
        return directory_ / (".manifest.tmp-" + std::to_string(process) + "-" +
                             std::to_string(serial));
    }

    WriteResult atomic_replace(const std::filesystem::path& destination,
                               const std::vector<std::uint8_t>& bytes) const {
        std::filesystem::path temporary;
#ifdef _WIN32
        HANDLE file = INVALID_HANDLE_VALUE;
        for (unsigned attempt = 0; attempt < 32; ++attempt) {
            temporary = temporary_path();
            file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr,
                CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_WRITE_THROUGH, nullptr);
            if (file != INVALID_HANDLE_VALUE) break;
            const auto error = GetLastError();
            if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS)
                return WriteResult::IoError;
        }
        if (file == INVALID_HANDLE_VALUE) return WriteResult::IoError;
        DWORD written = 0;
        bool ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()),
                            &written, nullptr) != 0 && written == static_cast<DWORD>(bytes.size());
        if (ok) ok = FlushFileBuffers(file) != 0;
        if (!CloseHandle(file)) ok = false;
        if (!ok) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            return WriteResult::Indeterminate;
        }
        std::vector<std::uint8_t> verified;
        if (read_bytes(temporary, verified) != FileRegionHandoffJournalLoadResult::Loaded || verified != bytes) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            return WriteResult::Indeterminate;
        }
        if (!MoveFileExW(temporary.c_str(), destination.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            return WriteResult::Indeterminate;
        }
        return WriteResult::Durable;
#else
        int fd = -1;
        for (unsigned attempt = 0; attempt < 32; ++attempt) {
            temporary = temporary_path();
            fd = ::openat(directory_fd_, temporary.filename().c_str(),
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd >= 0) break;
            if (errno != EEXIST) return WriteResult::IoError;
        }
        if (fd < 0) return WriteResult::IoError;
        std::size_t offset = 0;
        bool ok = true;
        while (offset < bytes.size()) {
            const auto count = ::write(fd, bytes.data() + offset, bytes.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { ok = false; break; }
            offset += static_cast<std::size_t>(count);
        }
        if (ok && ::fsync(fd) != 0) ok = false;
        if (::close(fd) != 0) ok = false;
        if (!ok) {
            ::unlinkat(directory_fd_, temporary.filename().c_str(), 0);
            return WriteResult::Indeterminate;
        }
        std::vector<std::uint8_t> verified;
        if (read_bytes(temporary, verified) != FileRegionHandoffJournalLoadResult::Loaded || verified != bytes) {
            ::unlinkat(directory_fd_, temporary.filename().c_str(), 0);
            return WriteResult::Indeterminate;
        }
        if (::renameat(directory_fd_, temporary.filename().c_str(),
                       directory_fd_, destination.filename().c_str()) != 0) {
            ::unlinkat(directory_fd_, temporary.filename().c_str(), 0);
            return WriteResult::Indeterminate;
        }
        return ::fsync(directory_fd_) == 0 ? WriteResult::Durable : WriteResult::Indeterminate;
#endif
    }

    std::filesystem::path directory_;
#ifndef _WIN32
    int directory_fd_{-1};
#endif
    mutable std::mutex mutex_;
};

} // namespace dwe::world
