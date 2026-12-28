#pragma once

#include "dwe/world/RegionHandoffJournalLogSegment.h"
#include "dwe/world/FileRegionHandoffJournalCoordinationLock.h"
#include "dwe/world/FileRegionHandoffJournalLoadResult.h"
#include "dwe/world/FileStorePathSafety.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <ios>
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

enum class FileRegionHandoffJournalActiveSegmentResult : std::uint8_t {
    Durable, AlreadyInitialized, Conflict, InvalidRecord, CapacityExceeded,
    LockNotHeld, NotWritten, Indeterminate
};

// Mutable DWHL segment writer. The caller must hold the journal-wide
// coordination lock across initialize/append/load and any generation publish.
// It appends one fixed-size record; existing segment bytes are never rewritten.
class FileRegionHandoffJournalActiveSegmentStore final {
public:
    explicit FileRegionHandoffJournalActiveSegmentStore(
        std::filesystem::path file,
        std::size_t max_bytes = 256u * 1024u * 1024u)
        : file_(std::move(file)), max_bytes_(max_bytes) {
        if (file_.empty() || file_.filename().empty() ||
            max_bytes_ < RegionHandoffJournalLogSegmentCodec::header_size() ||
            max_bytes_ > static_cast<std::size_t>(
                std::numeric_limits<std::streamoff>::max()))
            throw std::invalid_argument("invalid active log segment configuration");
        auto parent = file_.parent_path();
        if (parent.empty()) parent = std::filesystem::current_path();
        file_store_path_detail::ensure_directory_tree_without_symlinks(parent);
#ifndef _WIN32
        filename_ = file_.filename().string();
        parent_fd_ = file_store_path_detail::open_directory_without_symlinks(parent);
        if (parent_fd_ < 0)
            throw std::runtime_error("cannot securely open active log segment directory");
#endif
    }

    ~FileRegionHandoffJournalActiveSegmentStore() {
#ifndef _WIN32
        if (parent_fd_ >= 0) ::close(parent_fd_);
#endif
    }

    FileRegionHandoffJournalActiveSegmentStore(
        const FileRegionHandoffJournalActiveSegmentStore&) = delete;
    FileRegionHandoffJournalActiveSegmentStore& operator=(
        const FileRegionHandoffJournalActiveSegmentStore&) = delete;

    FileRegionHandoffJournalActiveSegmentResult initialize(
        std::uint64_t generation, std::uint64_t base_sequence,
        const FileRegionHandoffJournalCoordinationLock& lock) const {
        if (!lock.owns_lock())
            return FileRegionHandoffJournalActiveSegmentResult::LockNotHeld;
        const auto header = RegionHandoffJournalLogSegmentCodec::encode_header(
            generation, base_sequence);
        if (!header || header->size() > max_bytes_)
            return FileRegionHandoffJournalActiveSegmentResult::InvalidRecord;
#ifndef _WIN32
        if (!directory_is_linked())
            return FileRegionHandoffJournalActiveSegmentResult::NotWritten;
        const int fd = ::openat(parent_fd_, filename_.c_str(),
            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        if (fd < 0) {
            if (errno != EEXIST) return FileRegionHandoffJournalActiveSegmentResult::NotWritten;
            std::vector<std::uint8_t> existing;
            const auto result = read_bytes(existing);
            if (result != FileRegionHandoffJournalLoadResult::Loaded)
                return result == FileRegionHandoffJournalLoadResult::Missing
                    ? FileRegionHandoffJournalActiveSegmentResult::NotWritten
                    : FileRegionHandoffJournalActiveSegmentResult::Indeterminate;
            return existing == *header
                ? FileRegionHandoffJournalActiveSegmentResult::AlreadyInitialized
                : FileRegionHandoffJournalActiveSegmentResult::Conflict;
        }
        std::size_t offset = 0;
        bool ok = write_all(fd, *header, offset);
        if (ok) ok = ::fsync(fd) == 0;
        const bool closed = ::close(fd) == 0;
        if (!ok || !closed)
            return FileRegionHandoffJournalActiveSegmentResult::Indeterminate;
        return ::fsync(parent_fd_) == 0
            ? FileRegionHandoffJournalActiveSegmentResult::Durable
            : FileRegionHandoffJournalActiveSegmentResult::Indeterminate;
#else
        HANDLE file = CreateFileW(file_.c_str(), GENERIC_WRITE | GENERIC_READ, 0,
            nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH |
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            if (GetLastError() != ERROR_FILE_EXISTS && GetLastError() != ERROR_ALREADY_EXISTS)
                return FileRegionHandoffJournalActiveSegmentResult::NotWritten;
            std::vector<std::uint8_t> existing;
            const auto result = read_bytes(existing);
            if (result != FileRegionHandoffJournalLoadResult::Loaded)
                return result == FileRegionHandoffJournalLoadResult::Missing
                    ? FileRegionHandoffJournalActiveSegmentResult::NotWritten
                    : FileRegionHandoffJournalActiveSegmentResult::Indeterminate;
            return existing == *header
                ? FileRegionHandoffJournalActiveSegmentResult::AlreadyInitialized
                : FileRegionHandoffJournalActiveSegmentResult::Conflict;
        }
        bool ok = write_all(file, *header);
        if (ok) ok = FlushFileBuffers(file) != 0;
        const bool closed = CloseHandle(file) != 0;
        if (!ok || !closed)
            return FileRegionHandoffJournalActiveSegmentResult::Indeterminate;
        return FileRegionHandoffJournalActiveSegmentResult::Durable;
#endif
    }

    FileRegionHandoffJournalActiveSegmentResult append(
        std::uint64_t generation, std::uint64_t base_sequence,
        const RegionHandoffJournalRecord& record, std::uint64_t expected_sequence,
        const FileRegionHandoffJournalCoordinationLock& lock) const {
        if (!lock.owns_lock())
            return FileRegionHandoffJournalActiveSegmentResult::LockNotHeld;
        if (record.sequence != expected_sequence)
            return FileRegionHandoffJournalActiveSegmentResult::Conflict;
        if (expected_sequence <= base_sequence)
            return FileRegionHandoffJournalActiveSegmentResult::InvalidRecord;
        const auto encoded = RegionHandoffJournalLogSegmentCodec::encode_next_record(
            record, expected_sequence);
        if (!encoded)
            return FileRegionHandoffJournalActiveSegmentResult::InvalidRecord;
#ifndef _WIN32
        if (!directory_is_linked())
            return FileRegionHandoffJournalActiveSegmentResult::NotWritten;
        const int fd = ::openat(parent_fd_, filename_.c_str(),
            O_RDWR | O_APPEND | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return FileRegionHandoffJournalActiveSegmentResult::NotWritten;
        struct stat st{};
        bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0;
        std::vector<std::uint8_t> header(RegionHandoffJournalLogSegmentCodec::header_size());
        if (ok) ok = read_exact_at(fd, header, 0);
        std::uint64_t found_generation{}, found_base{};
        if (ok) ok = RegionHandoffJournalLogSegmentCodec::decode_header(
            header, found_generation, found_base) &&
            found_generation == generation && found_base == base_sequence;
        const auto header_size = RegionHandoffJournalLogSegmentCodec::header_size();
        const auto size = ok ? static_cast<std::uint64_t>(st.st_size) : 0;
        const bool capacity_exceeded = ok &&
            (size > max_bytes_ || encoded->size() > max_bytes_ - std::min<std::uint64_t>(size, max_bytes_));
        ok = ok && size >= header_size &&
             (size - header_size) % region_handoff_journal_detail::encoded_bytes == 0 &&
             !capacity_exceeded;
        const auto count = ok ? (size - header_size) /
            region_handoff_journal_detail::encoded_bytes : 0;
        ok = ok && count < std::numeric_limits<std::uint64_t>::max() &&
             base_sequence < std::numeric_limits<std::uint64_t>::max() - count &&
             expected_sequence == base_sequence + count + 1;
        if (ok && count != 0) {
            std::vector<std::uint8_t> tail(region_handoff_journal_detail::encoded_bytes);
            RegionHandoffJournalRecord last;
            ok = read_exact_at(fd, tail, static_cast<off_t>(
                size - region_handoff_journal_detail::encoded_bytes)) &&
                 RegionHandoffJournalCodec::decode(tail, last) &&
                 last.sequence == expected_sequence - 1;
        }
        if (!ok) {
            ::close(fd);
            return capacity_exceeded ? FileRegionHandoffJournalActiveSegmentResult::CapacityExceeded
                                     : FileRegionHandoffJournalActiveSegmentResult::Conflict;
        }
        std::size_t offset = 0;
        bool written = write_all(fd, *encoded, offset);
        if (written) written = ::fsync(fd) == 0;
        const bool closed = ::close(fd) == 0;
        if (!written || !closed)
            return offset == 0 ? FileRegionHandoffJournalActiveSegmentResult::NotWritten
                               : FileRegionHandoffJournalActiveSegmentResult::Indeterminate;
        return ::fsync(parent_fd_) == 0
            ? FileRegionHandoffJournalActiveSegmentResult::Durable
            : FileRegionHandoffJournalActiveSegmentResult::Indeterminate;
#else
        HANDLE file = CreateFileW(file_.c_str(), GENERIC_READ | FILE_APPEND_DATA,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH |
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return FileRegionHandoffJournalActiveSegmentResult::NotWritten;
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        FILE_STANDARD_INFO standard{};
        LARGE_INTEGER size_value{};
        bool ok = GetFileType(file) == FILE_TYPE_DISK &&
            GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) &&
            (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
            GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard)) &&
            !standard.Directory && GetFileSizeEx(file, &size_value) && size_value.QuadPart >= 0;
        const auto size = ok ? static_cast<std::uint64_t>(size_value.QuadPart) : 0;
        std::vector<std::uint8_t> header(RegionHandoffJournalLogSegmentCodec::header_size());
        if (ok) ok = read_exact_at(file, header, 0);
        std::uint64_t found_generation{}, found_base{};
        if (ok) ok = RegionHandoffJournalLogSegmentCodec::decode_header(
            header, found_generation, found_base) &&
            found_generation == generation && found_base == base_sequence;
        const auto header_size = RegionHandoffJournalLogSegmentCodec::header_size();
        const bool capacity_exceeded = ok &&
            (size > max_bytes_ || encoded->size() > max_bytes_ - std::min<std::uint64_t>(size, max_bytes_));
        ok = ok && size >= header_size &&
            (size - header_size) % region_handoff_journal_detail::encoded_bytes == 0 &&
            !capacity_exceeded;
        const auto count = ok ? (size - header_size) /
            region_handoff_journal_detail::encoded_bytes : 0;
        ok = ok && count < std::numeric_limits<std::uint64_t>::max() &&
            base_sequence < std::numeric_limits<std::uint64_t>::max() - count &&
            expected_sequence == base_sequence + count + 1;
        if (ok && count != 0) {
            std::vector<std::uint8_t> tail(region_handoff_journal_detail::encoded_bytes);
            RegionHandoffJournalRecord last;
            ok = read_exact_at(file, tail, size - region_handoff_journal_detail::encoded_bytes) &&
                RegionHandoffJournalCodec::decode(tail, last) &&
                last.sequence == expected_sequence - 1;
        }
        if (!ok) {
            CloseHandle(file);
            return capacity_exceeded ? FileRegionHandoffJournalActiveSegmentResult::CapacityExceeded
                                     : FileRegionHandoffJournalActiveSegmentResult::Conflict;
        }
        bool wrote = write_all(file, *encoded);
        if (wrote) wrote = FlushFileBuffers(file) != 0;
        const bool closed = CloseHandle(file) != 0;
        if (!wrote || !closed)
            return FileRegionHandoffJournalActiveSegmentResult::Indeterminate;
        return FileRegionHandoffJournalActiveSegmentResult::Durable;
#endif
    }

    FileRegionHandoffJournalLoadResult load(
        std::uint64_t generation, std::uint64_t base_sequence,
        RegionHandoffJournalLogSegment& out,
        const FileRegionHandoffJournalCoordinationLock& lock) const {
        if (!lock.owns_lock()) return FileRegionHandoffJournalLoadResult::IoError;
        std::vector<std::uint8_t> bytes;
        const auto result = read_bytes(bytes);
        if (result != FileRegionHandoffJournalLoadResult::Loaded) return result;
        RegionHandoffJournalLogSegment decoded;
        if (!RegionHandoffJournalLogSegmentCodec::decode(bytes, decoded) ||
            decoded.generation != generation || decoded.base_sequence != base_sequence)
            return FileRegionHandoffJournalLoadResult::InvalidData;
        out = std::move(decoded);
        return FileRegionHandoffJournalLoadResult::Loaded;
    }

private:
#ifndef _WIN32
    bool directory_is_linked() const noexcept {
        struct stat st{};
        return parent_fd_ >= 0 && ::fstat(parent_fd_, &st) == 0 &&
            S_ISDIR(st.st_mode) && st.st_nlink != 0;
    }
    static bool write_all(int fd, const std::vector<std::uint8_t>& bytes,
                          std::size_t& offset) {
        while (offset < bytes.size()) {
            const auto n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            offset += static_cast<std::size_t>(n);
        }
        return true;
    }
    static bool read_exact_at(int fd, std::vector<std::uint8_t>& bytes, off_t position) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const auto n = ::pread(fd, bytes.data() + offset, bytes.size() - offset,
                                   position + static_cast<off_t>(offset));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            offset += static_cast<std::size_t>(n);
        }
        return true;
    }
#else
    static bool write_all(HANDLE file, const std::vector<std::uint8_t>& bytes) {
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            DWORD written = 0;
            const auto amount = static_cast<DWORD>(std::min<std::size_t>(
                bytes.size() - offset, 1u << 20));
            if (!WriteFile(file, bytes.data() + offset, amount, &written, nullptr) ||
                written == 0) return false;
            offset += written;
        }
        return true;
    }
    static bool read_exact_at(HANDLE file, std::vector<std::uint8_t>& bytes,
                              std::uint64_t position) {
        LARGE_INTEGER offset_value{};
        offset_value.QuadPart = static_cast<LONGLONG>(position);
        if (!SetFilePointerEx(file, offset_value, nullptr, FILE_BEGIN)) return false;
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            DWORD received = 0;
            const auto amount = static_cast<DWORD>(std::min<std::size_t>(
                bytes.size() - offset, 1u << 20));
            if (!ReadFile(file, bytes.data() + offset, amount, &received, nullptr) ||
                received == 0) return false;
            offset += received;
        }
        return true;
    }
#endif

    FileRegionHandoffJournalLoadResult read_bytes(std::vector<std::uint8_t>& out) const {
#ifdef _WIN32
        HANDLE file = CreateFileW(file_.c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return GetLastError() == ERROR_FILE_NOT_FOUND
                ? FileRegionHandoffJournalLoadResult::Missing
                : FileRegionHandoffJournalLoadResult::IoError;
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        FILE_STANDARD_INFO standard{};
        LARGE_INTEGER size{};
        bool ok = GetFileType(file) == FILE_TYPE_DISK &&
            GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) &&
            (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
            GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard)) &&
            !standard.Directory && GetFileSizeEx(file, &size) && size.QuadPart >= 0 &&
            static_cast<unsigned long long>(size.QuadPart) <= max_bytes_;
        if (ok) out.resize(static_cast<std::size_t>(size.QuadPart));
        if (ok) ok = read_exact_at(file, out, 0);
        if (!CloseHandle(file)) ok = false;
        return ok ? FileRegionHandoffJournalLoadResult::Loaded
                  : FileRegionHandoffJournalLoadResult::IoError;
#else
        if (!directory_is_linked()) return FileRegionHandoffJournalLoadResult::IoError;
        const int fd = ::openat(parent_fd_, filename_.c_str(),
            O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return errno == ENOENT ? FileRegionHandoffJournalLoadResult::Missing
                                          : FileRegionHandoffJournalLoadResult::IoError;
        struct stat st{};
        bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0 &&
            static_cast<unsigned long long>(st.st_size) <= max_bytes_;
        if (ok) out.resize(static_cast<std::size_t>(st.st_size));
        std::size_t offset = 0;
        while (ok && offset < out.size()) {
            const auto n = ::read(fd, out.data() + offset, out.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ok = false; break; }
            offset += static_cast<std::size_t>(n);
        }
        if (::close(fd) != 0) ok = false;
        return ok ? FileRegionHandoffJournalLoadResult::Loaded
                  : FileRegionHandoffJournalLoadResult::IoError;
#endif
    }

    std::filesystem::path file_;
#ifndef _WIN32
    std::string filename_;
    int parent_fd_{-1};
#endif
    std::size_t max_bytes_;
};

} // namespace dwe::world
