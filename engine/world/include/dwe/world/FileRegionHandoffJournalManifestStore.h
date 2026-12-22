#pragma once

#include "dwe/world/RegionHandoffJournalManifest.h"
#include "dwe/world/FileRegionHandoffJournalCoordinationLock.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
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

// Publishes the active manifest only after preserving the previous active bytes.
// This primitive does not coordinate with journal appends or validate referenced
// checkpoint/log files; callers must hold the journal-wide writer/recovery lock.
class FileRegionHandoffJournalManifestStore final {
public:
    explicit FileRegionHandoffJournalManifestStore(std::filesystem::path directory)
        : directory_(std::move(directory)) {
        if (directory_.empty())
            throw std::invalid_argument("invalid manifest store directory");
        std::error_code ec;
        std::filesystem::create_directories(directory_, ec);
        if (ec || !std::filesystem::is_directory(directory_, ec) || ec)
            throw std::runtime_error("cannot create manifest store directory");
    }

    RegionHandoffJournalManifestStoreResult publish(
        const RegionHandoffJournalManifest& manifest,
        const FileRegionHandoffJournalCoordinationLock& coordination_lock) const {
        if (!coordination_lock.owns_lock())
            return RegionHandoffJournalManifestStoreResult::LockNotHeld;
        auto encoded = RegionHandoffJournalManifestCodec::encode(manifest);
        if (!encoded) return RegionHandoffJournalManifestStoreResult::InvalidManifest;

        std::lock_guard lock(mutex_);
        const auto active = active_path();
        const auto previous = previous_path();
        std::vector<std::uint8_t> current;
        const bool active_exists = path_exists(active);
        if (active_exists) {
            bool active_corrupt = false;
            if (!read_bytes(active, current)) {
                // read_bytes deliberately accepts only the fixed manifest size.
                // A different on-disk size is corruption, not an I/O failure.
                std::error_code size_error;
                const auto active_size = std::filesystem::file_size(active, size_error);
                if (size_error || active_size == 64)
                    return RegionHandoffJournalManifestStoreResult::Indeterminate;
                active_corrupt = true;
            }
            RegionHandoffJournalManifest decoded;
            if (active_corrupt || !RegionHandoffJournalManifestCodec::decode(current, decoded)) {
                // Do not copy corrupt active bytes over the last known-good
                // previous manifest. Validate that fallback and advance beyond it.
                if (path_exists(previous)) {
                    std::vector<std::uint8_t> previous_bytes;
                    if (!read_bytes(previous, previous_bytes))
                        return RegionHandoffJournalManifestStoreResult::Indeterminate;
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
        }

        const auto result = atomic_replace(active, *encoded);
        if (result == WriteResult::Durable)
            return RegionHandoffJournalManifestStoreResult::Durable;
        return result == WriteResult::IoError
            ? RegionHandoffJournalManifestStoreResult::IoError
            : RegionHandoffJournalManifestStoreResult::Indeterminate;
    }

    // Returns valid candidates in recovery order: active first, previous second.
    // A corrupt active file does not prevent the previous candidate being returned.
    bool load_candidates(std::vector<RegionHandoffJournalManifest>& out) const {
        std::lock_guard lock(mutex_);
        out.clear();
        for (const auto& path : {active_path(), previous_path()}) {
            if (!path_exists(path)) continue;
            std::vector<std::uint8_t> bytes;
            if (!read_bytes(path, bytes)) continue;
            RegionHandoffJournalManifest decoded;
            if (RegionHandoffJournalManifestCodec::decode(bytes, decoded))
                out.push_back(decoded);
        }
        return !out.empty();
    }

private:
    enum class WriteResult : std::uint8_t { Durable, IoError, Indeterminate };

    std::filesystem::path active_path() const { return directory_ / "manifest.active.dwhm"; }
    std::filesystem::path previous_path() const { return directory_ / "manifest.previous.dwhm"; }

    bool path_exists(const std::filesystem::path& path) const {
        std::error_code ec;
        const bool exists = std::filesystem::exists(path, ec);
        return exists || static_cast<bool>(ec);
    }

    bool read_bytes(const std::filesystem::path& path,
                    std::vector<std::uint8_t>& out) const {
        std::error_code ec;
        const auto size = std::filesystem::file_size(path, ec);
        if (ec || size != 64) return false;
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
#ifdef _WIN32
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER actual{};
        bool ok = GetFileSizeEx(file, &actual) != 0 && actual.QuadPart == 64;
        DWORD received = 0;
        if (ok) ok = ReadFile(file, bytes.data(), 64, &received, nullptr) != 0 &&
                     received == 64;
        if (!CloseHandle(file)) ok = false;
        if (!ok) return false;
#else
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return false;
        std::size_t offset = 0;
        bool ok = true;
        while (offset < bytes.size()) {
            const auto count = ::read(fd, bytes.data() + offset, bytes.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) { ok = false; break; }
            offset += static_cast<std::size_t>(count);
        }
        if (::close(fd) != 0) ok = false;
        if (!ok) return false;
#endif
        out = std::move(bytes);
        return true;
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
        if (!read_bytes(temporary, verified) || verified != bytes) {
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
            fd = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL |
                        O_CLOEXEC, 0600);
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
            ::unlink(temporary.c_str());
            return WriteResult::Indeterminate;
        }
        std::vector<std::uint8_t> verified;
        if (!read_bytes(temporary, verified) || verified != bytes) {
            ::unlink(temporary.c_str());
            return WriteResult::Indeterminate;
        }
        if (::rename(temporary.c_str(), destination.c_str()) != 0) {
            ::unlink(temporary.c_str());
            return WriteResult::Indeterminate;
        }
        const int dir = ::open(directory_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dir < 0) return WriteResult::Indeterminate;
        const bool synced = ::fsync(dir) == 0;
        const bool closed = ::close(dir) == 0;
        return synced && closed ? WriteResult::Durable : WriteResult::Indeterminate;
#endif
    }

    std::filesystem::path directory_;
    mutable std::mutex mutex_;
};

} // namespace dwe::world
