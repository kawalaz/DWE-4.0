#pragma once

#include "dwe/world/FileStorePathSafety.h"

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <utility>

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

enum class FileRegionHandoffJournalLockResult : std::uint8_t { Acquired, AlreadyOwned, Busy, IoError };

// Explicit journal-wide process lock. Hold one instance across a complete
// append/recovery/manifest-publication transaction. Store-local locks remain
// independent and must not be used as substitutes for this coordination lock.
class FileRegionHandoffJournalCoordinationLock final {
public:
    explicit FileRegionHandoffJournalCoordinationLock(std::filesystem::path file)
        : file_(std::move(file)) {
        if (file_.empty())
            throw std::invalid_argument("invalid handoff coordination lock path");
        auto parent = file_.parent_path();
        if (parent.empty()) parent = std::filesystem::current_path();
        file_store_path_detail::ensure_directory_tree_without_symlinks(parent);
#ifndef _WIN32
        parent_fd_ = file_store_path_detail::open_directory_without_symlinks(parent);
        if (parent_fd_ < 0)
            throw std::runtime_error("cannot securely open handoff coordination lock directory");
#endif
#ifdef _WIN32
        handle_ = CreateFileW(file_.c_str(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE)
            throw std::runtime_error("cannot open handoff coordination lock");
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        FILE_STANDARD_INFO standard{};
        if (GetFileType(handle_) != FILE_TYPE_DISK ||
            !GetFileInformationByHandleEx(handle_, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
            (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
            !GetFileInformationByHandleEx(handle_, FileStandardInfo, &standard, sizeof(standard)) ||
            standard.Directory) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
            throw std::runtime_error("handoff coordination lock must be a regular file");
        }
#else
        fd_ = ::openat(parent_fd_, file_.filename().c_str(),
                       O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        if (fd_ < 0) {
            ::close(parent_fd_);
            parent_fd_ = -1;
            throw std::runtime_error("cannot open handoff coordination lock");
        }
        struct stat opened{};
        if (::fstat(fd_, &opened) != 0 || !S_ISREG(opened.st_mode)) {
            ::close(fd_);
            fd_ = -1;
            ::close(parent_fd_);
            parent_fd_ = -1;
            throw std::runtime_error("handoff coordination lock must be a regular file");
        }
#endif
    }

    ~FileRegionHandoffJournalCoordinationLock() {
        unlock();
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#else
        if (fd_ >= 0) ::close(fd_);
        if (parent_fd_ >= 0) ::close(parent_fd_);
#endif
    }

    FileRegionHandoffJournalCoordinationLock(
        const FileRegionHandoffJournalCoordinationLock&) = delete;
    FileRegionHandoffJournalCoordinationLock& operator=(
        const FileRegionHandoffJournalCoordinationLock&) = delete;

    // Serializes journal operations within this process. The OS lock above
    // excludes other processes; this recursive mutex additionally prevents
    // an append from racing a rotation on the same lock object.
    std::unique_lock<std::recursive_mutex> acquire_local_transaction() const {
        return std::unique_lock<std::recursive_mutex>(local_transaction_mutex_);
    }

    FileRegionHandoffJournalLockResult try_lock_result() noexcept {
        std::lock_guard<std::recursive_mutex> state_guard(local_transaction_mutex_);
#ifndef _WIN32
        if (!parent_directory_is_linked()) return FileRegionHandoffJournalLockResult::IoError;
#endif
        if (locked_) return FileRegionHandoffJournalLockResult::AlreadyOwned;
#ifdef _WIN32
        OVERLAPPED overlap{};
        if (!LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                        0, MAXDWORD, MAXDWORD, &overlap)) {
            return GetLastError() == ERROR_LOCK_VIOLATION
                ? FileRegionHandoffJournalLockResult::Busy
                : FileRegionHandoffJournalLockResult::IoError;
        }
        overlap_ = overlap;
#else
        if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            if (errno == EWOULDBLOCK || errno == EAGAIN)
                return FileRegionHandoffJournalLockResult::Busy;
            return FileRegionHandoffJournalLockResult::IoError;
        }
#endif
        locked_ = true;
        return FileRegionHandoffJournalLockResult::Acquired;
    }

    FileRegionHandoffJournalLockResult lock() noexcept {
        std::lock_guard<std::recursive_mutex> state_guard(local_transaction_mutex_);
#ifndef _WIN32
        if (!parent_directory_is_linked()) return FileRegionHandoffJournalLockResult::IoError;
#endif
        if (locked_) return FileRegionHandoffJournalLockResult::AlreadyOwned;
#ifdef _WIN32
        OVERLAPPED overlap{};
        if (!LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD, &overlap))
            return FileRegionHandoffJournalLockResult::IoError;
        overlap_ = overlap;
#else
        int result = 0;
        do {
            result = ::flock(fd_, LOCK_EX);
        } while (result != 0 && errno == EINTR);
        if (result != 0) return FileRegionHandoffJournalLockResult::IoError;
#endif
        locked_ = true;
        return FileRegionHandoffJournalLockResult::Acquired;
    }

    bool try_lock() noexcept {
        const auto result = try_lock_result();
        return result == FileRegionHandoffJournalLockResult::Acquired ||
               result == FileRegionHandoffJournalLockResult::AlreadyOwned;
    }

    void unlock() noexcept {
        std::lock_guard<std::recursive_mutex> state_guard(local_transaction_mutex_);
        if (!locked_) return;
#ifdef _WIN32
        UnlockFileEx(handle_, 0, MAXDWORD, MAXDWORD, &overlap_);
#else
        ::flock(fd_, LOCK_UN);
#endif
        locked_ = false;
    }

    bool owns_lock() const noexcept {
        std::lock_guard<std::recursive_mutex> state_guard(local_transaction_mutex_);
#ifndef _WIN32
        return locked_ && parent_directory_is_linked();
#else
        return locked_;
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
    mutable std::recursive_mutex local_transaction_mutex_;
    std::filesystem::path file_;
#ifdef _WIN32
    HANDLE handle_{INVALID_HANDLE_VALUE};
    OVERLAPPED overlap_{};
#else
    int parent_fd_{-1};
    int fd_{-1};
#endif
    bool locked_{false};
};

} // namespace dwe::world
