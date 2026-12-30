#pragma once

#include "dwe/world/RegionHandoffJournal.h"
#include "dwe/world/FileRegionHandoffJournalCoordinationLock.h"
#include "dwe/world/FileStorePathSafety.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <mutex>
#include <stdexcept>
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
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace dwe::world {

// Append-only local journal adapter. Use one instance as the serialized writer.
// The OS file lock coordinates readers/writers across processes; each append is
// flushed before Durable is returned. A torn final record is retained so journal
// recovery reports CorruptRecord instead of silently accepting a shorter history.
class FileRegionHandoffJournalStore final : public IRegionHandoffJournalStore {
public:
    explicit FileRegionHandoffJournalStore(
        std::filesystem::path file,
        std::size_t max_bytes = 256u * 1024u * 1024u)
        : file_(std::move(file)), max_bytes_(max_bytes) {
        if (file_.empty() || max_bytes_ < region_handoff_journal_detail::encoded_bytes ||
            max_bytes_ > static_cast<std::size_t>(
                std::numeric_limits<std::streamoff>::max()))
            throw std::invalid_argument("invalid handoff journal store configuration");
        auto parent = file_.parent_path();
        if (parent.empty()) parent = std::filesystem::current_path();
        if (file_.filename().empty())
            throw std::invalid_argument("journal path must name a file");
        file_store_path_detail::ensure_directory_tree_without_symlinks(parent);
#ifndef _WIN32
        filename_ = file_.filename().string();
        parent_fd_ = file_store_path_detail::open_directory_without_symlinks(parent);
        if (parent_fd_ < 0)
            throw std::runtime_error("cannot securely open journal parent directory");
#endif
    }

    ~FileRegionHandoffJournalStore() override {
#ifndef _WIN32
        if (parent_fd_ >= 0) ::close(parent_fd_);
#endif
    }

    RegionHandoffJournalAppendResult append_and_flush(
        std::span<const std::uint8_t> record,
        const FileRegionHandoffJournalCoordinationLock* coordination_lock = nullptr) override {
        if (!coordination_lock || !coordination_lock->owns_lock())
            return RegionHandoffJournalAppendResult::LockNotHeld;
        if (record.size() != region_handoff_journal_detail::encoded_bytes)
            return RegionHandoffJournalAppendResult::NotWritten;
        std::lock_guard lock(mutex_);
#ifndef _WIN32
        if (!parent_directory_is_linked())
            return RegionHandoffJournalAppendResult::NotWritten;
#endif
#ifdef _WIN32
        HANDLE file = CreateFileW(file_.c_str(), FILE_APPEND_DATA | GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) return RegionHandoffJournalAppendResult::NotWritten;
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        FILE_STANDARD_INFO standard{};
        if (GetFileType(file) != FILE_TYPE_DISK ||
            !GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
            (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            !GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard)) ||
            standard.Directory) {
            CloseHandle(file);
            return RegionHandoffJournalAppendResult::NotWritten;
        }
        OVERLAPPED overlap{};
        if (!LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &overlap)) {
            CloseHandle(file);
            return RegionHandoffJournalAppendResult::NotWritten;
        }
        LARGE_INTEGER size{};
        bool ok = GetFileSizeEx(file, &size) != 0 && size.QuadPart >= 0 &&
                  static_cast<unsigned long long>(size.QuadPart) <= max_bytes_ &&
                  record.size() <= max_bytes_ - static_cast<std::size_t>(
                      std::max<LONGLONG>(0, size.QuadPart));
        std::size_t offset = 0;
        while (ok && offset < record.size()) {
            DWORD written = 0;
            const auto amount = static_cast<DWORD>(record.size() - offset);
            if (!WriteFile(file, record.data() + offset, amount, &written, nullptr) ||
                written == 0) { ok = false; break; }
            offset += written;
        }
        if (ok) ok = FlushFileBuffers(file) != 0;
        UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &overlap);
        const bool closed = CloseHandle(file) != 0;
        if (!ok) return offset == 0 ? RegionHandoffJournalAppendResult::NotWritten
                                    : RegionHandoffJournalAppendResult::Indeterminate;
        return closed ? RegionHandoffJournalAppendResult::Durable
                      : RegionHandoffJournalAppendResult::Indeterminate;
#else
        const int fd = ::openat(parent_fd_, filename_.c_str(),
                                 O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC |
                                 O_NOFOLLOW | O_NONBLOCK, 0600);
        if (fd < 0) return RegionHandoffJournalAppendResult::NotWritten;
        struct stat opened{};
        if (::fstat(fd, &opened) != 0 || !S_ISREG(opened.st_mode)) {
            ::close(fd);
            return RegionHandoffJournalAppendResult::NotWritten;
        }
        if (::flock(fd, LOCK_EX) != 0) {
            ::close(fd);
            return RegionHandoffJournalAppendResult::NotWritten;
        }
        struct stat st{};
        bool ok = ::fstat(fd, &st) == 0 && st.st_size >= 0 &&
                  static_cast<unsigned long long>(st.st_size) <= max_bytes_ &&
                  record.size() <= max_bytes_ - static_cast<std::size_t>(
                      std::max<off_t>(0, st.st_size));
        std::size_t offset = 0;
        while (ok && offset < record.size()) {
            const auto written = ::write(fd, record.data() + offset, record.size() - offset);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) { ok = false; break; }
            offset += static_cast<std::size_t>(written);
        }
        if (ok && ::fsync(fd) != 0) ok = false;
        ::flock(fd, LOCK_UN);
        const bool closed = ::close(fd) == 0;
        if (!ok) return offset == 0 ? RegionHandoffJournalAppendResult::NotWritten
                                    : RegionHandoffJournalAppendResult::Indeterminate;
        if (!closed) return RegionHandoffJournalAppendResult::Indeterminate;
        return ::fsync(parent_fd_) == 0
            ? RegionHandoffJournalAppendResult::Durable
            : RegionHandoffJournalAppendResult::Indeterminate;
#endif
    }

    bool read_all(std::vector<std::vector<std::uint8_t>>& out) override {
        std::lock_guard lock(mutex_);
        out.clear();
#ifndef _WIN32
        if (!parent_directory_is_linked()) return false;
#endif
#ifdef _WIN32
        HANDLE file = CreateFileW(file_.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return GetLastError() == ERROR_FILE_NOT_FOUND;
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        FILE_STANDARD_INFO standard{};
        if (GetFileType(file) != FILE_TYPE_DISK ||
            !GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
            (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            !GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard)) ||
            standard.Directory) {
            CloseHandle(file);
            return false;
        }
        OVERLAPPED overlap{};
        if (!LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &overlap)) {
            CloseHandle(file);
            return false;
        }
        LARGE_INTEGER size{};
        bool ok = GetFileSizeEx(file, &size) != 0 && size.QuadPart >= 0 &&
                  static_cast<unsigned long long>(size.QuadPart) <= max_bytes_;
        std::vector<std::uint8_t> bytes;
        if (ok) bytes.resize(static_cast<std::size_t>(size.QuadPart));
        std::size_t offset = 0;
        while (ok && offset < bytes.size()) {
            DWORD received = 0;
            const auto amount = static_cast<DWORD>(std::min<std::size_t>(
                bytes.size() - offset, static_cast<std::size_t>(1u << 20)));
            if (!ReadFile(file, bytes.data() + offset, amount, &received, nullptr) ||
                received == 0) { ok = false; break; }
            offset += received;
        }
        UnlockFileEx(file, 0, MAXDWORD, MAXDWORD, &overlap);
        if (!CloseHandle(file)) ok = false;
        if (!ok) return false;
        split_records(bytes, out);
        return true;
#else
        const int fd = ::openat(parent_fd_, filename_.c_str(),
                                O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return errno == ENOENT;
        struct stat opened{};
        if (::fstat(fd, &opened) != 0 || !S_ISREG(opened.st_mode)) {
            ::close(fd);
            return false;
        }
        if (::flock(fd, LOCK_EX) != 0) { ::close(fd); return false; }
        struct stat st{};
        bool ok = ::fstat(fd, &st) == 0 && st.st_size >= 0 &&
                  static_cast<unsigned long long>(st.st_size) <= max_bytes_;
        std::vector<std::uint8_t> bytes;
        if (ok) bytes.resize(static_cast<std::size_t>(st.st_size));
        std::size_t offset = 0;
        while (ok && offset < bytes.size()) {
            const auto received = ::read(fd, bytes.data() + offset, bytes.size() - offset);
            if (received < 0 && errno == EINTR) continue;
            if (received <= 0) { ok = false; break; }
            offset += static_cast<std::size_t>(received);
        }
        ::flock(fd, LOCK_UN);
        if (::close(fd) != 0) ok = false;
        if (!ok) return false;
        split_records(bytes, out);
        return true;
#endif
    }

private:
#ifndef _WIN32
    bool parent_directory_is_linked() const noexcept {
        struct stat directory_info{};
        return parent_fd_ >= 0 && ::fstat(parent_fd_, &directory_info) == 0 &&
               S_ISDIR(directory_info.st_mode) && directory_info.st_nlink != 0;
    }
#endif

    static void split_records(const std::vector<std::uint8_t>& bytes,
                              std::vector<std::vector<std::uint8_t>>& out) {
        constexpr auto record_bytes = region_handoff_journal_detail::encoded_bytes;
        for (std::size_t offset = 0; offset < bytes.size(); offset += record_bytes) {
            const auto count = std::min(record_bytes, bytes.size() - offset);
            out.emplace_back(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                             bytes.begin() + static_cast<std::ptrdiff_t>(offset + count));
        }
    }

    std::filesystem::path file_;
#ifndef _WIN32
    std::string filename_;
    int parent_fd_{-1};
#endif
    std::size_t max_bytes_;
    std::mutex mutex_;
};

} // namespace dwe::world
