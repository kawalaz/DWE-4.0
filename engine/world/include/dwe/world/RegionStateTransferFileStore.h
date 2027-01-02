#pragma once

#include "dwe/world/RegionStateTransfer.h"
#include "dwe/world/FileStorePathSafety.h"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <system_error>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <dirent.h>
#endif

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

namespace region_snapshot_store_detail {
inline bool file_size_unchanged(std::uint64_t before,
                                std::uint64_t after) noexcept {
    return before == after;
}

enum class TemporaryCreateAttempt { Created, Collision, Failed };

template <class TryCreate>
bool create_temporary_with_collision_retry(TryCreate&& try_create) {
    for (std::size_t attempt = 0; attempt < 64; ++attempt) {
        switch (try_create()) {
        case TemporaryCreateAttempt::Created: return true;
        case TemporaryCreateAttempt::Collision: continue;
        case TemporaryCreateAttempt::Failed: return false;
        }
    }
    return false;
}

template <class IsDirectoryLinked, class SyncDirectory>
RegionStateSnapshotStoreWriteResult classify_existing_record(
    bool same_record, IsDirectoryLinked&& is_directory_linked,
    SyncDirectory&& sync_directory) {
    if (!same_record) return RegionStateSnapshotStoreWriteResult::NotWritten;
    if (!is_directory_linked() || !sync_directory())
        return RegionStateSnapshotStoreWriteResult::Indeterminate;
    return RegionStateSnapshotStoreWriteResult::Durable;
}
} // namespace region_snapshot_store_detail

enum class RegionSnapshotStoreFileKind {
    Snapshot,
    Temporary,
    Other
};

struct RegionSnapshotStoreFileInfo {
    std::string filename;
    RegionSnapshotStoreFileKind kind{RegionSnapshotStoreFileKind::Other};
    std::uint64_t transfer_id{};
    std::uintmax_t size_bytes{};
    bool regular_file{};
    bool verified_snapshot{};
};

enum class RegionSnapshotStoreHealth {
    Healthy,
    NeedsReconciliation,
    Unreadable
};

struct RegionSnapshotStoreInspection {
    RegionSnapshotStoreHealth health{RegionSnapshotStoreHealth::Unreadable};
    std::vector<RegionSnapshotStoreFileInfo> files;
    std::error_code error;
};

// One file per transfer ID. Writes are create-only and idempotent only for
// identical records. Use a local filesystem honoring fsync/FlushFileBuffers
// and atomic no-replace link/rename semantics.
class FileRegionStateSnapshotStore final : public IRegionStateSnapshotStore {
public:
    explicit FileRegionStateSnapshotStore(std::filesystem::path directory,
                                          std::size_t max_record_bytes = 64u * 1024u * 1024u,
                                          std::size_t max_inventory_entries = 100000)
        : directory_(std::move(directory)), max_record_bytes_(max_record_bytes),
          max_inventory_entries_(max_inventory_entries) {
        if (directory_.empty() || max_record_bytes_ < 108 || max_inventory_entries_ == 0 ||
            max_record_bytes_ > static_cast<std::size_t>(
                std::numeric_limits<std::streamoff>::max()))
            throw std::invalid_argument("invalid snapshot store configuration");
        file_store_path_detail::ensure_directory_tree_without_symlinks(directory_);
#ifndef _WIN32
        directory_fd_ = file_store_path_detail::open_directory_without_symlinks(directory_);
        if (directory_fd_ < 0)
            throw std::system_error(errno, std::generic_category(),
                                    "cannot pin snapshot store directory");
#endif
    }

    ~FileRegionStateSnapshotStore() override {
#ifndef _WIN32
        if (directory_fd_ >= 0) ::close(directory_fd_);
#endif
    }

    RegionStateSnapshotStoreWriteResult write(
        std::uint64_t transfer_id, const RegionStateTransferManifest& manifest,
        std::span<const std::uint8_t> payload) override {
        if (!transfer_id || !valid_manifest(manifest) || payload.empty() ||
            payload.size() > max_record_bytes_ - 96 ||
            manifest.payload_bytes != payload.size() ||
            region_transfer_detail::checksum(payload) != manifest.checksum)
            return RegionStateSnapshotStoreWriteResult::NotWritten;
        const auto bytes = encode(transfer_id, manifest, payload);
#ifdef _WIN32
        const auto destination = record_path(transfer_id);
#else
        const auto filename = record_filename(transfer_id);
#endif
        std::lock_guard lock(mutex_);
#ifndef _WIN32
        if (!directory_is_linked())
            return RegionStateSnapshotStoreWriteResult::NotWritten;
#endif
        StoredRegionStateSnapshot existing;
        if (read_unlocked(transfer_id, existing))
            return classify_existing_record(existing, manifest, payload);
#ifdef _WIN32
        std::error_code exists_error;
        const bool destination_exists = std::filesystem::exists(destination, exists_error);
        if (exists_error) return RegionStateSnapshotStoreWriteResult::Indeterminate;
#else
        struct stat destination_info{};
        const bool destination_exists =
            ::fstatat(directory_fd_, filename.c_str(), &destination_info, AT_SYMLINK_NOFOLLOW) == 0;
        if (!destination_exists && errno != ENOENT)
            return RegionStateSnapshotStoreWriteResult::Indeterminate;
#endif
        if (destination_exists) {
            // Another store instance may have published the immutable record
            // between our initial read and this existence check. Retry the
            // read on every platform: visibility and successful open can be
            // briefly reordered by filesystem caches/filter drivers.
            for (int attempt = 0; attempt < 50; ++attempt) {
                StoredRegionStateSnapshot raced;
                if (read_unlocked(transfer_id, raced))
                    return classify_existing_record(raced, manifest, payload);
#ifdef _WIN32
                Sleep(1);
#else
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
            }
            return RegionStateSnapshotStoreWriteResult::Indeterminate;
        }

#ifdef _WIN32
        std::filesystem::path temporary;
        HANDLE file = INVALID_HANDLE_VALUE;
        const bool temporary_created = region_snapshot_store_detail::create_temporary_with_collision_retry([&] {
            temporary = temporary_path(transfer_id);
            file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE)
                return region_snapshot_store_detail::TemporaryCreateAttempt::Created;
            const DWORD error = GetLastError();
            return error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS
                ? region_snapshot_store_detail::TemporaryCreateAttempt::Collision
                : region_snapshot_store_detail::TemporaryCreateAttempt::Failed;
        });
        if (!temporary_created)
            return RegionStateSnapshotStoreWriteResult::NotWritten;
#else
        std::string temporary_name;
        int fd = -1;
        const bool temporary_created = region_snapshot_store_detail::create_temporary_with_collision_retry([&] {
            temporary_name = temporary_filename(transfer_id);
            fd = ::openat(directory_fd_, temporary_name.c_str(),
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd >= 0) return region_snapshot_store_detail::TemporaryCreateAttempt::Created;
            return errno == EEXIST
                ? region_snapshot_store_detail::TemporaryCreateAttempt::Collision
                : region_snapshot_store_detail::TemporaryCreateAttempt::Failed;
        });
        if (!temporary_created)
            return RegionStateSnapshotStoreWriteResult::NotWritten;
#endif
#ifdef _WIN32
        bool ok = true;
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            DWORD written = 0;
            const auto amount = static_cast<DWORD>(std::min<std::size_t>(
                bytes.size() - offset, static_cast<std::size_t>(1u << 20)));
            if (!WriteFile(file, bytes.data() + offset, amount, &written, nullptr) ||
                written == 0) { ok = false; break; }
            offset += written;
        }
        if (ok) ok = FlushFileBuffers(file) != 0;
        if (!CloseHandle(file)) ok = false;
        if (!ok) {
            DeleteFileW(temporary.c_str());
            return RegionStateSnapshotStoreWriteResult::Indeterminate;
        }
        if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
            const DWORD error = GetLastError();
            DeleteFileW(temporary.c_str());

            // Windows filesystems may report either FILE_EXISTS/ALREADY_EXISTS
            // or ACCESS_DENIED when a no-replace move races with another
            // publisher. Resolve the outcome from the destination itself,
            // rather than relying on a filesystem-specific error mapping.
            // The winning publisher has closed and flushed its temporary file
            // before the atomic move. Still, retry briefly because some Windows
            // filesystem/filter-driver combinations can expose the destination
            // before a concurrent reader can open it.
            for (int attempt = 0; attempt < 50; ++attempt) {
                StoredRegionStateSnapshot raced;
                if (read_unlocked(transfer_id, raced))
                    return classify_existing_record(raced, manifest, payload);
                Sleep(1);
            }

            const DWORD attributes = GetFileAttributesW(destination.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES)
                return RegionStateSnapshotStoreWriteResult::Indeterminate;
            return error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS
                ? RegionStateSnapshotStoreWriteResult::NotWritten
                : RegionStateSnapshotStoreWriteResult::Indeterminate;
        }
#else
        bool ok = true;
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const auto n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ok = false; break; }
            offset += static_cast<std::size_t>(n);
        }
        if (ok && ::fsync(fd) != 0) ok = false;
        if (::close(fd) != 0) ok = false;
        if (!ok) {
            ::unlinkat(directory_fd_, temporary_name.c_str(), 0);
            return RegionStateSnapshotStoreWriteResult::Indeterminate;
        }
        if (::linkat(directory_fd_, temporary_name.c_str(),
                     directory_fd_, filename.c_str(), 0) != 0) {
            const int error = errno;
            ::unlinkat(directory_fd_, temporary_name.c_str(), 0);
            if (error == EEXIST) {
                // link() lost the no-replace race. The winner's record is
                // immutable and fully written before link(), but allow a
                // bounded retry for filesystems with delayed reader visibility.
                for (int attempt = 0; attempt < 50; ++attempt) {
                    StoredRegionStateSnapshot raced;
                    if (read_unlocked(transfer_id, raced))
                        return classify_existing_record(raced, manifest, payload);
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                return RegionStateSnapshotStoreWriteResult::Indeterminate;
            }
            return RegionStateSnapshotStoreWriteResult::Indeterminate;
        }
        if (::unlinkat(directory_fd_, temporary_name.c_str(), 0) != 0)
            return RegionStateSnapshotStoreWriteResult::Indeterminate;
        const bool directory_synced = ::fsync(directory_fd_) == 0;
        if (!directory_synced) return RegionStateSnapshotStoreWriteResult::Indeterminate;
#endif
        return RegionStateSnapshotStoreWriteResult::Durable;
    }

    bool read(std::uint64_t transfer_id, StoredRegionStateSnapshot& out) const override {
        if (!transfer_id) return false;
        std::lock_guard lock(mutex_);
#ifndef _WIN32
        if (!directory_is_linked()) return false;
#endif
        return read_unlocked(transfer_id, out);
    }

    // Read-only inventory for startup diagnostics and operator reconciliation.
    // Temporary files are reported, never removed; callers must not infer that
    // an old-looking temporary file is safe to delete while another process writes.
    std::vector<RegionSnapshotStoreFileInfo> scan_files() const {
        std::lock_guard lock(mutex_);
        std::vector<RegionSnapshotStoreFileInfo> entries;
        const auto append_entry = [&](RegionSnapshotStoreFileInfo&& info) {
            if (entries.size() >= max_inventory_entries_)
                throw std::system_error(
                    std::make_error_code(std::errc::file_too_large),
                    "snapshot store inventory exceeds configured entry limit");
            entries.push_back(std::move(info));
        };
#ifdef _WIN32
        std::error_code ec;
        std::filesystem::directory_iterator it(directory_, ec), end;
        if (ec) throw std::system_error(ec, "cannot scan snapshot store directory");
        while (it != end) {
            RegionSnapshotStoreFileInfo info;
            info.filename = it->path().filename().string();
            inspect_entry_metadata(info.filename, info.regular_file, info.size_bytes);
#else
        // An open directory descriptor remains usable after rename, but an
        // unlinked directory must not look like a healthy, empty snapshot store.
        struct stat pinned_directory_info{};
        if (::fstat(directory_fd_, &pinned_directory_info) != 0)
            throw std::system_error(errno, std::generic_category(),
                                    "cannot inspect pinned snapshot store directory");
        if (pinned_directory_info.st_nlink == 0)
            throw std::system_error(std::make_error_code(std::errc::no_such_file_or_directory),
                                    "snapshot store directory was removed");
        const int scan_fd = ::openat(directory_fd_, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (scan_fd < 0)
            throw std::system_error(errno, std::generic_category(), "cannot duplicate snapshot store directory");
        std::unique_ptr<DIR, int(*)(DIR*)> directory(::fdopendir(scan_fd), &::closedir);
        if (!directory) {
            const int error = errno;
            ::close(scan_fd);
            throw std::system_error(error, std::generic_category(), "cannot scan snapshot store directory");
        }
        errno = 0;
        while (dirent* entry = ::readdir(directory.get())) {
            const std::string_view entry_name(entry->d_name);
            if (entry_name == "." || entry_name == "..") { errno = 0; continue; }
            RegionSnapshotStoreFileInfo info;
            info.filename.assign(entry_name);
            inspect_entry_metadata(info.filename, info.regular_file, info.size_bytes);
#endif
            if (!info.regular_file) {
                append_entry(std::move(info));
                // Even non-regular entries must advance the iterator. Continuing
                // without incrementing would repeatedly report the same directory
                // or symlink and prevent startup inspection from completing.
#ifdef _WIN32
                it.increment(ec);
                if (ec) throw std::system_error(ec, "cannot continue snapshot store scan");
#else
                errno = 0;
#endif
                continue;
            }

            const auto name = std::string_view(info.filename);
            const auto parse_number = [](std::string_view value, std::uint64_t& parsed) {
                if (value.empty()) return false;
                const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
                return result.ec == std::errc{} && result.ptr == value.data() + value.size();
            };
            if (name.ends_with(".dwss")) {
                const auto id_text = name.substr(0, name.size() - 5);
                if (parse_number(id_text, info.transfer_id) && info.transfer_id != 0) {
                    info.kind = RegionSnapshotStoreFileKind::Snapshot;
                    // Inventory entries must verify the file that their name
                    // canonically identifies. An alias such as 00009101.dwss
                    // must not inherit verification from 9101.dwss.
                    StoredRegionStateSnapshot snapshot;
                    info.verified_snapshot =
                        id_text == std::to_string(info.transfer_id) &&
                        read_unlocked(info.transfer_id, snapshot);
                }
            } else if (name.ends_with(".tmp")) {
                const auto stem = name.substr(0, name.size() - 4);
                const auto first = stem.find('.');
                const auto second = first == std::string_view::npos
                    ? std::string_view::npos : stem.find('.', first + 1);
                std::uint64_t transfer{}, process{}, counter{};
                if (first != std::string_view::npos && second != std::string_view::npos &&
                    stem.find('.', second + 1) == std::string_view::npos &&
                    parse_number(stem.substr(0, first), transfer) && transfer != 0 &&
                    parse_number(stem.substr(first + 1, second - first - 1), process) &&
                    parse_number(stem.substr(second + 1), counter)) {
                    info.kind = RegionSnapshotStoreFileKind::Temporary;
                    info.transfer_id = transfer;
                }
            }
            append_entry(std::move(info));

            // increment(ec) may set the iterator to end on failure. Check the
            // error immediately, before the loop condition can hide a partial scan.
#ifdef _WIN32
            it.increment(ec);
            if (ec) throw std::system_error(ec, "cannot continue snapshot store scan");
#else
            errno = 0;
#endif
        }
#ifndef _WIN32
        const int scan_error = errno;
        const int close_result = ::closedir(directory.release());
        if (close_result != 0 && scan_error == 0)
            throw std::system_error(errno, std::generic_category(), "cannot close snapshot store scan");
        if (scan_error != 0)
            throw std::system_error(scan_error, std::generic_category(), "cannot continue snapshot store scan");
#endif
        return entries;
    }

    // Startup-safe, read-only validation. A clean store contains only verified
    // immutable snapshots. Temporary, malformed, unknown, or non-regular
    // entries require host/operator reconciliation; scan failures are Unreadable.
    // This method never deletes, repairs, or adopts files.
    RegionSnapshotStoreInspection inspect() const {
        RegionSnapshotStoreInspection report;
        try {
            report.files = scan_files();
        } catch (const std::system_error& error) {
            report.health = RegionSnapshotStoreHealth::Unreadable;
            report.error = error.code();
            return report;
        }

        report.health = RegionSnapshotStoreHealth::Healthy;
        for (const auto& file : report.files) {
            if (file.kind != RegionSnapshotStoreFileKind::Snapshot ||
                !file.regular_file || !file.verified_snapshot) {
                report.health = RegionSnapshotStoreHealth::NeedsReconciliation;
                break;
            }
        }
        return report;
    }

private:
    static bool valid_manifest(const RegionStateTransferManifest& manifest) noexcept {
        return static_cast<bool>(manifest.region) &&
            static_cast<bool>(manifest.source) &&
            static_cast<bool>(manifest.target) &&
            manifest.source != manifest.target &&
            manifest.source_epoch != 0 && manifest.sequence != 0 &&
            manifest.payload_bytes >= 12 && manifest.chunk_count != 0 &&
            manifest.chunk_count <= manifest.payload_bytes &&
            manifest.entity_count <= std::numeric_limits<std::uint32_t>::max() &&
            (manifest.payload_bytes - 12) % 99 == 0 &&
            (manifest.payload_bytes - 12) / 99 == manifest.entity_count;
    }
#ifndef _WIN32
    bool directory_is_linked() const noexcept {
        struct stat directory_info{};
        return directory_fd_ >= 0 && ::fstat(directory_fd_, &directory_info) == 0 &&
               S_ISDIR(directory_info.st_mode) && directory_info.st_nlink != 0;
    }
#endif
    // Obtain type and size from one no-follow filesystem object observation.
    // A symlink swap between separate status() and file_size() calls could
    // otherwise make inventory report metadata from an unrelated target.
    void inspect_entry_metadata(std::string_view filename,
                                bool& regular_file, std::uintmax_t& size_bytes) const {
        regular_file = false;
        size_bytes = 0;
#ifdef _WIN32
        const auto path = directory_ / std::filesystem::path(filename);
        HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING,
                                  FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
                                  nullptr);
        if (file == INVALID_HANDLE_VALUE)
            throw std::system_error(static_cast<int>(GetLastError()),
                                    std::system_category(), "cannot inspect snapshot store entry");
        BY_HANDLE_FILE_INFORMATION info{};
        const bool queried = GetFileInformationByHandle(file, &info) != 0;
        const DWORD query_error = queried ? ERROR_SUCCESS : GetLastError();
        SetLastError(ERROR_SUCCESS);
        const DWORD file_type = queried ? GetFileType(file) : FILE_TYPE_UNKNOWN;
        const DWORD type_error = file_type == FILE_TYPE_UNKNOWN ? GetLastError() : ERROR_SUCCESS;
        const bool closed = CloseHandle(file) != 0;
        if (!queried)
            throw std::system_error(static_cast<int>(query_error), std::system_category(),
                                    "cannot inspect snapshot store entry");
        if (file_type == FILE_TYPE_UNKNOWN)
            throw std::system_error(static_cast<int>(type_error), std::system_category(),
                                    "cannot inspect snapshot store entry type");
        regular_file = file_type == FILE_TYPE_DISK &&
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
        if (regular_file)
            size_bytes = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        if (!closed)
            throw std::system_error(static_cast<int>(GetLastError()), std::system_category(),
                                    "cannot close snapshot store entry");
#else
        struct stat info{};
        const std::string name(filename);
        if (::fstatat(directory_fd_, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0)
            throw std::system_error(errno, std::generic_category(),
                                    "cannot inspect snapshot store entry");
        regular_file = S_ISREG(info.st_mode);
        if (regular_file) {
            if (info.st_size < 0)
                throw std::system_error(std::make_error_code(std::errc::file_too_large),
                                        "invalid snapshot store entry size");
            size_bytes = static_cast<std::uintmax_t>(info.st_size);
        }
#endif
    }

    static constexpr std::size_t header_bytes_ = 88;
    static void put(std::vector<std::uint8_t>& out, std::uint64_t value) {
        for (int shift = 56; shift >= 0; shift -= 8)
            out.push_back(static_cast<std::uint8_t>(value >> shift));
    }
    static bool get(std::span<const std::uint8_t> in, std::size_t& pos, std::uint64_t& value) {
        if (pos > in.size() || in.size() - pos < 8) return false;
        value = 0;
        for (int i = 0; i < 8; ++i) value = (value << 8) | in[pos++];
        return true;
    }
    static std::vector<std::uint8_t> encode(
        std::uint64_t id, const RegionStateTransferManifest& m,
        std::span<const std::uint8_t> payload) {
        std::vector<std::uint8_t> out;
        out.reserve(96 + payload.size());
        out.insert(out.end(), {'D','W','S','S'});
        out.push_back(1); out.insert(out.end(), 3, 0);
        put(out, id); put(out, m.region.value); put(out, m.source.value);
        put(out, m.target.value); put(out, m.source_epoch); put(out, m.sequence);
        put(out, m.checksum); put(out, m.entity_count); put(out, m.payload_bytes);
        put(out, m.chunk_count);
        out.insert(out.end(), payload.begin(), payload.end());
        put(out, region_transfer_detail::checksum(out));
        return out;
    }
    RegionStateSnapshotStoreWriteResult classify_existing_record(
        const StoredRegionStateSnapshot& existing,
        const RegionStateTransferManifest& manifest,
        std::span<const std::uint8_t> payload) const {
        // A previous publisher may have exposed the final name but failed to
        // confirm directory-entry durability. Re-sync before an idempotent
        // retry reports Durable; reading the file alone is not that guarantee.
        return region_snapshot_store_detail::classify_existing_record(
            identical(existing, manifest, payload),
            [this] {
#ifdef _WIN32
                return true;
#else
                return directory_is_linked();
#endif
            },
            [this] {
#ifdef _WIN32
                return true; // MoveFileExW(MOVEFILE_WRITE_THROUGH) is the publication barrier.
#else
                return ::fsync(directory_fd_) == 0;
#endif
            });
    }

    static bool identical(const StoredRegionStateSnapshot& old,
                          const RegionStateTransferManifest& m,
                          std::span<const std::uint8_t> payload) {
        const auto& a = old.manifest;
        return a.region == m.region && a.source == m.source && a.target == m.target &&
            a.source_epoch == m.source_epoch && a.sequence == m.sequence &&
            a.checksum == m.checksum && a.entity_count == m.entity_count &&
            a.payload_bytes == m.payload_bytes && a.chunk_count == m.chunk_count &&
            old.payload.size() == payload.size() &&
            std::equal(old.payload.begin(), old.payload.end(), payload.begin());
    }
    std::string record_filename(std::uint64_t id) const {
        return std::to_string(id) + ".dwss";
    }
    std::filesystem::path record_path(std::uint64_t id) const {
        return directory_ / record_filename(id);
    }
    std::string temporary_filename(std::uint64_t id) const {
        static std::atomic<std::uint64_t> counter{0};
#ifdef _WIN32
        const auto process = static_cast<std::uint64_t>(GetCurrentProcessId());
#else
        const auto process = static_cast<std::uint64_t>(::getpid());
#endif
        return std::to_string(id) + "." + std::to_string(process) + "." +
               std::to_string(counter.fetch_add(1)) + ".tmp";
    }
    std::filesystem::path temporary_path(std::uint64_t id) const {
        return directory_ / temporary_filename(id);
    }
    bool read_unlocked(std::uint64_t id, StoredRegionStateSnapshot& out) const {
        if (id == 0) return false;
#ifdef _WIN32
        const auto path = record_path(id);
#else
        const auto filename = record_filename(id);
#endif
        std::vector<std::uint8_t> bytes;
#ifdef _WIN32
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING,
                                  FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
                                  nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        BY_HANDLE_FILE_INFORMATION info{};
        bool ok = GetFileInformationByHandle(file, &info) != 0 &&
                  info.nNumberOfLinks == 1 &&
                  (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY |
                                            FILE_ATTRIBUTE_REPARSE_POINT)) == 0;
        SetLastError(ERROR_SUCCESS);
        const DWORD file_type = ok ? GetFileType(file) : FILE_TYPE_UNKNOWN;
        const DWORD type_error = file_type == FILE_TYPE_UNKNOWN ? GetLastError() : ERROR_SUCCESS;
        if (file_type != FILE_TYPE_DISK) {
            CloseHandle(file);
            if (file_type == FILE_TYPE_UNKNOWN && type_error != ERROR_SUCCESS)
                SetLastError(type_error);
            return false;
        }
        const auto size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) |
                          info.nFileSizeLow;
        if (!ok || size < 96 || size > max_record_bytes_) {
            CloseHandle(file);
            return false;
        }
        bytes.resize(static_cast<std::size_t>(size));
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            DWORD amount = 0;
            const auto request = static_cast<DWORD>(std::min<std::size_t>(
                bytes.size() - offset, static_cast<std::size_t>(1u << 20)));
            if (!ReadFile(file, bytes.data() + offset, request, &amount, nullptr) ||
                amount == 0) {
                ok = false;
                break;
            }
            offset += amount;
        }
        BY_HANDLE_FILE_INFORMATION final_info{};
        if (!GetFileInformationByHandle(file, &final_info) ||
            final_info.nFileSizeHigh != info.nFileSizeHigh ||
            final_info.nFileSizeLow != info.nFileSizeLow ||
            final_info.nNumberOfLinks != 1)
            ok = false;
        if (!CloseHandle(file)) ok = false;
        if (!ok || offset != bytes.size()) return false;
#else
        const int file = ::openat(directory_fd_, filename.c_str(),
                                  O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (file < 0) return false;
        struct stat info{};
        bool ok = ::fstat(file, &info) == 0 && S_ISREG(info.st_mode) &&
                  info.st_nlink == 1 && info.st_size >= 96 &&
                  static_cast<std::uintmax_t>(info.st_size) <= max_record_bytes_;
        if (!ok) {
            ::close(file);
            return false;
        }
        bytes.resize(static_cast<std::size_t>(info.st_size));
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const auto amount = ::read(file, bytes.data() + offset, bytes.size() - offset);
            if (amount < 0 && errno == EINTR) continue;
            if (amount <= 0) {
                ok = false;
                break;
            }
            offset += static_cast<std::size_t>(amount);
        }
        struct stat final_info{};
        if (::fstat(file, &final_info) != 0 ||
            final_info.st_dev != info.st_dev || final_info.st_ino != info.st_ino ||
            final_info.st_nlink != 1 || final_info.st_size != info.st_size)
            ok = false;
        if (::close(file) != 0) ok = false;
        if (!ok || offset != bytes.size()) return false;
#endif
        if (bytes[0] != 'D' || bytes[1] != 'W' || bytes[2] != 'S' || bytes[3] != 'S' ||
            bytes[4] != 1 || bytes[5] || bytes[6] || bytes[7]) return false;
        const auto checksum_offset = bytes.size() - 8;
        std::size_t checksum_pos = checksum_offset;
        std::uint64_t stored_checksum{};
        if (!get(bytes, checksum_pos, stored_checksum) ||
            stored_checksum != region_transfer_detail::checksum(
                std::span<const std::uint8_t>(bytes).first(checksum_offset))) return false;
        std::size_t pos = 8;
        std::uint64_t stored_id{}, region{}, source{}, target{}, epoch{}, sequence{},
                      payload_checksum{}, entities{}, payload_size{}, chunks{};
        if (!get(bytes, pos, stored_id) || !get(bytes, pos, region) ||
            !get(bytes, pos, source) || !get(bytes, pos, target) ||
            !get(bytes, pos, epoch) || !get(bytes, pos, sequence) ||
            !get(bytes, pos, payload_checksum) || !get(bytes, pos, entities) ||
            !get(bytes, pos, payload_size) || !get(bytes, pos, chunks) ||
            stored_id != id || payload_size == 0 || payload_size != checksum_offset - header_bytes_ ||
            payload_size > max_record_bytes_ - 96 ||
            entities > std::numeric_limits<std::size_t>::max() ||
            chunks > std::numeric_limits<std::size_t>::max()) return false;
        StoredRegionStateSnapshot candidate;
        candidate.manifest = {RegionID{region}, ServerID{source}, ServerID{target},
            epoch, sequence, payload_checksum, static_cast<std::size_t>(entities),
            static_cast<std::size_t>(payload_size), static_cast<std::size_t>(chunks)};
        if (!valid_manifest(candidate.manifest)) return false;
        candidate.payload.assign(bytes.begin() + static_cast<std::ptrdiff_t>(header_bytes_),
                                 bytes.begin() + static_cast<std::ptrdiff_t>(checksum_offset));
        if (region_transfer_detail::checksum(candidate.payload) != payload_checksum) return false;
        out = std::move(candidate);
        return true;
    }

    std::filesystem::path directory_;
    std::size_t max_record_bytes_;
    std::size_t max_inventory_entries_;
    mutable std::mutex mutex_;
#ifndef _WIN32
    int directory_fd_{-1};
#endif
};

} // namespace dwe::world
