#pragma once
#include "dwe/world/RegionHandoffJournal.h"
#include "dwe/world/FileRegionHandoffJournalCoordinationLock.h"
#include "dwe/world/FileRegionHandoffJournalLoadResult.h"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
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
enum class RegionHandoffJournalCheckpointStoreResult : std::uint8_t {
 Durable, AlreadyExists, Conflict, InvalidCheckpoint, LockNotHeld, IoError, Indeterminate
};
// Immutable generation-file primitive only; publication requires the journal-wide lock.
class FileRegionHandoffJournalCheckpointStore final {
public:
 explicit FileRegionHandoffJournalCheckpointStore(std::filesystem::path directory,
     std::size_t max_bytes=256u*1024u*1024u)
  : directory_(std::move(directory)), max_bytes_(max_bytes) {
  if(directory_.empty()||max_bytes_<40u) throw std::invalid_argument("invalid checkpoint store configuration");
  std::error_code ec; std::filesystem::create_directories(directory_,ec);
  const auto directory_status=std::filesystem::symlink_status(directory_,ec);
  if(ec||!std::filesystem::is_directory(directory_status))
   throw std::runtime_error("cannot create checkpoint directory");
 }
 RegionHandoffJournalCheckpointStoreResult publish(const RegionHandoffJournalCheckpoint& checkpoint,
     const FileRegionHandoffJournalCoordinationLock& coordination_lock) const {
  if(!coordination_lock.owns_lock()) return RegionHandoffJournalCheckpointStoreResult::LockNotHeld;
  auto encoded=RegionHandoffJournalCheckpointCodec::encode(checkpoint);
  if(!encoded||encoded->size()>max_bytes_) return RegionHandoffJournalCheckpointStoreResult::InvalidCheckpoint;
  const auto destination=checkpoint_path(checkpoint.generation);
  std::vector<std::uint8_t> existing;
  const auto existing_result=read_bytes(destination,existing);
  if(existing_result==FileRegionHandoffJournalLoadResult::Loaded)
   return existing==*encoded?RegionHandoffJournalCheckpointStoreResult::AlreadyExists:
                              RegionHandoffJournalCheckpointStoreResult::Conflict;
  if(existing_result==FileRegionHandoffJournalLoadResult::InvalidData)
   return RegionHandoffJournalCheckpointStoreResult::Conflict;
  if(existing_result==FileRegionHandoffJournalLoadResult::IoError)
   return RegionHandoffJournalCheckpointStoreResult::Indeterminate;
  std::filesystem::path temporary;
#ifdef _WIN32
  HANDLE file=INVALID_HANDLE_VALUE;
  for(unsigned attempt=0;attempt<32;++attempt) {
   temporary=temporary_path(checkpoint.generation);
   file=CreateFileW(temporary.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,
                    FILE_ATTRIBUTE_TEMPORARY|FILE_FLAG_WRITE_THROUGH,nullptr);
   if(file!=INVALID_HANDLE_VALUE) break;
   const auto error=GetLastError();
   if(error!=ERROR_FILE_EXISTS&&error!=ERROR_ALREADY_EXISTS) return RegionHandoffJournalCheckpointStoreResult::IoError;
  }
  if(file==INVALID_HANDLE_VALUE) return RegionHandoffJournalCheckpointStoreResult::IoError;
  bool ok=true; std::size_t offset=0;
  while(offset<encoded->size()) {
   DWORD written=0; const auto amount=static_cast<DWORD>(std::min<std::size_t>(encoded->size()-offset,1u<<20));
   if(!WriteFile(file,encoded->data()+offset,amount,&written,nullptr)||!written){ok=false;break;}
   offset+=written;
  }
  if(ok) ok=FlushFileBuffers(file)!=0;
  const bool closed=CloseHandle(file)!=0;
  if(!ok||!closed) {
   std::error_code ignored;std::filesystem::remove(temporary,ignored);
   return offset==0?RegionHandoffJournalCheckpointStoreResult::IoError:RegionHandoffJournalCheckpointStoreResult::Indeterminate;
  }
  std::vector<std::uint8_t> verified;
  if(read_bytes(temporary,verified)!=FileRegionHandoffJournalLoadResult::Loaded||verified!=*encoded) {
   std::error_code ignored;std::filesystem::remove(temporary,ignored);
   return RegionHandoffJournalCheckpointStoreResult::Indeterminate;
  }
  if(!MoveFileExW(temporary.c_str(),destination.c_str(),MOVEFILE_WRITE_THROUGH)) {
   const auto error=GetLastError();std::error_code ignored;std::filesystem::remove(temporary,ignored);
   if(error==ERROR_FILE_EXISTS||error==ERROR_ALREADY_EXISTS) {
    if(read_bytes(destination,existing)!=FileRegionHandoffJournalLoadResult::Loaded) return RegionHandoffJournalCheckpointStoreResult::Indeterminate;
    return existing==*encoded?RegionHandoffJournalCheckpointStoreResult::AlreadyExists:
                               RegionHandoffJournalCheckpointStoreResult::Conflict;
   }
   return RegionHandoffJournalCheckpointStoreResult::Indeterminate;
  }
  return RegionHandoffJournalCheckpointStoreResult::Durable;
#else
  int fd=-1;
  for(unsigned attempt=0;attempt<32;++attempt) {
   temporary=temporary_path(checkpoint.generation);
   fd=::open(temporary.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
   if(fd>=0) break;
   if(errno!=EEXIST) return RegionHandoffJournalCheckpointStoreResult::IoError;
  }
  if(fd<0) return RegionHandoffJournalCheckpointStoreResult::IoError;
  bool ok=true;std::size_t offset=0;
  while(offset<encoded->size()) {
   const auto written=::write(fd,encoded->data()+offset,encoded->size()-offset);
   if(written<0&&errno==EINTR) continue;
   if(written<=0){ok=false;break;}
   offset+=static_cast<std::size_t>(written);
  }
  if(ok&&::fsync(fd)!=0) ok=false;
  const bool closed=::close(fd)==0;
  if(!ok||!closed) {
   ::unlink(temporary.c_str());
   return offset==0?RegionHandoffJournalCheckpointStoreResult::IoError:RegionHandoffJournalCheckpointStoreResult::Indeterminate;
  }
  std::vector<std::uint8_t> verified;
  if(read_bytes(temporary,verified)!=FileRegionHandoffJournalLoadResult::Loaded||verified!=*encoded) {
   ::unlink(temporary.c_str());return RegionHandoffJournalCheckpointStoreResult::Indeterminate;
  }
  if(::link(temporary.c_str(),destination.c_str())!=0) {
   const auto error=errno;::unlink(temporary.c_str());
   if(error==EEXIST) {
    if(read_bytes(destination,existing)!=FileRegionHandoffJournalLoadResult::Loaded) return RegionHandoffJournalCheckpointStoreResult::Indeterminate;
    return existing==*encoded?RegionHandoffJournalCheckpointStoreResult::AlreadyExists:
                               RegionHandoffJournalCheckpointStoreResult::Conflict;
   }
   return RegionHandoffJournalCheckpointStoreResult::Indeterminate;
  }
  if(::unlink(temporary.c_str())!=0) return RegionHandoffJournalCheckpointStoreResult::Indeterminate;
  const int dir=::open(directory_.c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC);
  if(dir<0) return RegionHandoffJournalCheckpointStoreResult::Indeterminate;
  const bool synced=::fsync(dir)==0;const bool dir_closed=::close(dir)==0;
  return synced&&dir_closed?RegionHandoffJournalCheckpointStoreResult::Durable:
                            RegionHandoffJournalCheckpointStoreResult::Indeterminate;
#endif
 }
 FileRegionHandoffJournalLoadResult load_result(
     std::uint64_t generation,RegionHandoffJournalCheckpoint& out) const {
  if(!generation)return FileRegionHandoffJournalLoadResult::InvalidData;
  std::vector<std::uint8_t> bytes;
  const auto read_result=read_bytes(checkpoint_path(generation),bytes);
  if(read_result!=FileRegionHandoffJournalLoadResult::Loaded)return read_result;
  RegionHandoffJournalCheckpoint decoded;
  if(!RegionHandoffJournalCheckpointCodec::decode(bytes,decoded)||decoded.generation!=generation)
   return FileRegionHandoffJournalLoadResult::InvalidData;
  out=std::move(decoded);return FileRegionHandoffJournalLoadResult::Loaded;
 }
 bool load(std::uint64_t generation,RegionHandoffJournalCheckpoint& out) const {
  return load_result(generation,out)==FileRegionHandoffJournalLoadResult::Loaded;
 }
private:
 std::filesystem::path checkpoint_path(std::uint64_t generation) const {
  return directory_/("checkpoint-"+std::to_string(generation)+".dwhc");
 }
 std::filesystem::path temporary_path(std::uint64_t generation) const {
  static std::atomic<std::uint64_t> counter{0};
#ifdef _WIN32
  const auto process=static_cast<unsigned long long>(GetCurrentProcessId());
#else
  const auto process=static_cast<unsigned long long>(::getpid());
#endif
  const auto serial=static_cast<unsigned long long>(counter.fetch_add(1,std::memory_order_relaxed));
  return directory_/(".checkpoint-"+std::to_string(generation)+".tmp-"+
      std::to_string(process)+"-"+std::to_string(serial));
 }
 FileRegionHandoffJournalLoadResult read_bytes(const std::filesystem::path& path,std::vector<std::uint8_t>& out) const {
  std::error_code status_error;
  const auto status=std::filesystem::symlink_status(path,status_error);
  if(status_error) {
   if(status_error==std::errc::no_such_file_or_directory)return FileRegionHandoffJournalLoadResult::Missing;
   return FileRegionHandoffJournalLoadResult::IoError;
  }
  if(!std::filesystem::exists(status))return FileRegionHandoffJournalLoadResult::Missing;
  if(!std::filesystem::is_regular_file(status))return FileRegionHandoffJournalLoadResult::IoError;
  std::error_code size_error;const auto size=std::filesystem::file_size(path,size_error);
  if(size_error)return FileRegionHandoffJournalLoadResult::IoError;
  if(size>max_bytes_||size>out.max_size())return FileRegionHandoffJournalLoadResult::InvalidData;
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
#ifdef _WIN32
  HANDLE file=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,
      FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
  if(file==INVALID_HANDLE_VALUE)return FileRegionHandoffJournalLoadResult::IoError;
  FILE_ATTRIBUTE_TAG_INFO attributes{}; FILE_STANDARD_INFO standard{}; LARGE_INTEGER actual{};
  bool ok=GetFileType(file)==FILE_TYPE_DISK&&
      GetFileInformationByHandleEx(file,FileAttributeTagInfo,&attributes,sizeof(attributes))!=0&&
      (attributes.FileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)==0&&
      GetFileInformationByHandleEx(file,FileStandardInfo,&standard,sizeof(standard))!=0&&
      !standard.Directory&&GetFileSizeEx(file,&actual)!=0&&actual.QuadPart>=0&&
      static_cast<unsigned long long>(actual.QuadPart)==size;
  std::size_t offset=0;
  while(ok&&offset<bytes.size()) {
   DWORD received=0;const auto amount=static_cast<DWORD>(std::min<std::size_t>(bytes.size()-offset,1u<<20));
   if(!ReadFile(file,bytes.data()+offset,amount,&received,nullptr)||!received){ok=false;break;}
   offset+=received;
  }
  if(!CloseHandle(file))ok=false;
  if(!ok)return FileRegionHandoffJournalLoadResult::IoError;
#else
  const int fd=::open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
  if(fd<0)return FileRegionHandoffJournalLoadResult::IoError;
  struct stat st{};bool ok=::fstat(fd,&st)==0&&S_ISREG(st.st_mode)&&st.st_size>=0&&static_cast<unsigned long long>(st.st_size)==size;
  std::size_t offset=0;
  while(ok&&offset<bytes.size()) {
   const auto received=::read(fd,bytes.data()+offset,bytes.size()-offset);
   if(received<0&&errno==EINTR)continue;
   if(received<=0){ok=false;break;}
   offset+=static_cast<std::size_t>(received);
  }
  if(::close(fd)!=0)ok=false;
  if(!ok)return FileRegionHandoffJournalLoadResult::IoError;
#endif
  out=std::move(bytes);return FileRegionHandoffJournalLoadResult::Loaded;
 }
 std::filesystem::path directory_;std::size_t max_bytes_;
};
} // namespace dwe::world
