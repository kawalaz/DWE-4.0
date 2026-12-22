#pragma once

#include <filesystem>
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
#include <sys/types.h>
#include <unistd.h>
#endif

namespace dwe::world {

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
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec || !std::filesystem::is_directory(parent, ec) || ec)
            throw std::runtime_error("cannot create handoff coordination lock directory");
#ifdef _WIN32
        handle_ = CreateFileW(file_.c_str(), GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE)
            throw std::runtime_error("cannot open handoff coordination lock");
#else
        fd_ = ::open(file_.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ < 0)
            throw std::runtime_error("cannot open handoff coordination lock");
#endif
    }

    ~FileRegionHandoffJournalCoordinationLock() {
        unlock();
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#else
        if (fd_ >= 0) ::close(fd_);
#endif
    }

    FileRegionHandoffJournalCoordinationLock(
        const FileRegionHandoffJournalCoordinationLock&) = delete;
    FileRegionHandoffJournalCoordinationLock& operator=(
        const FileRegionHandoffJournalCoordinationLock&) = delete;

    bool try_lock() noexcept {
        if (locked_) return true;
#ifdef _WIN32
        OVERLAPPED overlap{};
        if (!LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                        0, MAXDWORD, MAXDWORD, &overlap))
            return false;
        overlap_ = overlap;
#else
        if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) return false;
#endif
        locked_ = true;
        return true;
    }

    void unlock() noexcept {
        if (!locked_) return;
#ifdef _WIN32
        UnlockFileEx(handle_, 0, MAXDWORD, MAXDWORD, &overlap_);
#else
        ::flock(fd_, LOCK_UN);
#endif
        locked_ = false;
    }

    bool owns_lock() const noexcept { return locked_; }

private:
    std::filesystem::path file_;
#ifdef _WIN32
    HANDLE handle_{INVALID_HANDLE_VALUE};
    OVERLAPPED overlap_{};
#else
    int fd_{-1};
#endif
    bool locked_{false};
};

} // namespace dwe::world
