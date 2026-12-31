#pragma once
#include "dwe/world/FileRegionHandoffJournalCheckpointStore.h"
#include "dwe/world/FileRegionHandoffJournalLogSegmentStore.h"
#include "dwe/world/FileRegionHandoffJournalManifestStore.h"
#include "dwe/world/FileRegionHandoffJournalGenerationInventory.h"
#include "dwe/world/RegionHandoffJournalManifest.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <utility>
#include <vector>
namespace dwe::world {
enum class RegionHandoffJournalGenerationGcPlanResult : std::uint8_t {
 Ready, Collected, Indeterminate, InvalidInventory, LockNotHeld, InvalidManifest, IoError, InvalidRetainedGeneration
};
struct RegionHandoffJournalGenerationGcInventory {
 std::vector<std::uint64_t> checkpoint_generations;
 std::vector<std::uint64_t> log_segment_generations;
};
struct RegionHandoffJournalGenerationGcPlan {
 std::vector<std::uint64_t> obsolete_checkpoint_generations;
 std::vector<std::uint64_t> obsolete_log_segment_generations;
};
namespace region_handoff_journal_generation_gc_detail {
inline bool filter_candidates(const std::vector<std::uint64_t>& inventory,
 const std::vector<std::uint64_t>& protected_generations,std::size_t maximum_candidates,
 std::vector<std::uint64_t>& obsolete) {
 obsolete.clear();
 if(inventory.size()>maximum_candidates)return false;
 auto sorted=inventory;
 if(std::any_of(sorted.begin(),sorted.end(),[](std::uint64_t v){return v==0;}))return false;
 std::sort(sorted.begin(),sorted.end());
 if(std::adjacent_find(sorted.begin(),sorted.end())!=sorted.end())return false;
 for(const auto generation:sorted)
  if(!std::binary_search(protected_generations.begin(),protected_generations.end(),generation))
   obsolete.push_back(generation);
 return true;
}
inline FileRegionHandoffJournalLoadResult validate_retained_generation(
 const RegionHandoffJournalManifest& manifest,
 const FileRegionHandoffJournalCheckpointStore& checkpoints,
 const FileRegionHandoffJournalLogSegmentStore& segments) {
 RegionHandoffJournalCheckpoint checkpoint;
 const auto checkpoint_result=checkpoints.load_result(manifest.checkpoint_generation,checkpoint);
 if(checkpoint_result!=FileRegionHandoffJournalLoadResult::Loaded)return checkpoint_result;
 if(checkpoint.last_global_sequence!=manifest.base_sequence)
  return FileRegionHandoffJournalLoadResult::InvalidData;
 const auto bytes=RegionHandoffJournalCheckpointCodec::encode(checkpoint);
 if(!bytes||region_handoff_journal_detail::checksum(*bytes)!=manifest.checkpoint_digest)
  return FileRegionHandoffJournalLoadResult::InvalidData;
 RegionHandoffJournalLogSegment segment;
 return segments.load_result(manifest.log_generation,manifest.base_sequence,
  manifest.log_segment_digest,segment);
}
template<class DeleteOne>
inline RegionHandoffJournalGenerationGcPlanResult collect_candidates(
 const RegionHandoffJournalGenerationGcPlan& plan,
 const std::filesystem::path& checkpoint_directory,
 const std::filesystem::path& log_segment_directory,
 DeleteOne&& delete_one,
 RegionHandoffJournalGenerationGcPlan* completed_plan) {
 for(const auto generation:plan.obsolete_checkpoint_generations)
  if(!delete_one(checkpoint_directory,generation,true))
   return RegionHandoffJournalGenerationGcPlanResult::Indeterminate;
 for(const auto generation:plan.obsolete_log_segment_generations)
  if(!delete_one(log_segment_directory,generation,false))
   return RegionHandoffJournalGenerationGcPlanResult::Indeterminate;
 if(completed_plan)*completed_plan=plan;
 return RegionHandoffJournalGenerationGcPlanResult::Collected;
}
}
// Planning only: no deletion. Candidates may be supplied as a bounded inventory
// or enumerated from pinned directories by plan_from_directories().
class FileRegionHandoffJournalGenerationGarbageCollection final {
public:
 // Enumerate immutable candidates and validate retained manifests under one
 // local transaction gate while the caller holds the cross-process lock.
 static RegionHandoffJournalGenerationGcPlanResult plan_from_directories(
  const std::filesystem::path& checkpoint_directory,
  const std::filesystem::path& log_segment_directory,
  std::size_t maximum_candidates,
  const FileRegionHandoffJournalManifestStore& manifests,
  const FileRegionHandoffJournalCheckpointStore& checkpoints,
  const FileRegionHandoffJournalLogSegmentStore& segments,
  const FileRegionHandoffJournalCoordinationLock& coordination_lock,
  RegionHandoffJournalGenerationGcPlan& out) {
  out={};
  auto local_transaction=coordination_lock.acquire_local_transaction();
  if(!coordination_lock.owns_lock())return RegionHandoffJournalGenerationGcPlanResult::LockNotHeld;
  RegionHandoffJournalGenerationGcInventory inventory;
  const auto checkpoint_result=FileRegionHandoffJournalGenerationInventory::enumerate_checkpoints(
   checkpoint_directory,maximum_candidates,inventory.checkpoint_generations);
  if(checkpoint_result==RegionHandoffJournalGenerationInventoryResult::IoError)
   return RegionHandoffJournalGenerationGcPlanResult::IoError;
  if(checkpoint_result!=RegionHandoffJournalGenerationInventoryResult::Loaded)
   return RegionHandoffJournalGenerationGcPlanResult::InvalidInventory;
  const auto segment_result=FileRegionHandoffJournalGenerationInventory::enumerate_log_segments(
   log_segment_directory,maximum_candidates,inventory.log_segment_generations);
  if(segment_result==RegionHandoffJournalGenerationInventoryResult::IoError)
   return RegionHandoffJournalGenerationGcPlanResult::IoError;
  if(segment_result!=RegionHandoffJournalGenerationInventoryResult::Loaded)
   return RegionHandoffJournalGenerationGcPlanResult::InvalidInventory;
  return plan(inventory,maximum_candidates,manifests,checkpoints,segments,coordination_lock,out);
 }
 static RegionHandoffJournalGenerationGcPlanResult collect_from_directories(
  const std::filesystem::path& checkpoint_directory,
  const std::filesystem::path& log_segment_directory,
  std::size_t maximum_candidates,
  const FileRegionHandoffJournalManifestStore& manifests,
  const FileRegionHandoffJournalCheckpointStore& checkpoints,
  const FileRegionHandoffJournalLogSegmentStore& segments,
  const FileRegionHandoffJournalCoordinationLock& coordination_lock,
  RegionHandoffJournalGenerationGcPlan* completed_plan=nullptr) {
  if(completed_plan)*completed_plan={};
  auto local_transaction=coordination_lock.acquire_local_transaction();
  if(!coordination_lock.owns_lock())return RegionHandoffJournalGenerationGcPlanResult::LockNotHeld;
  RegionHandoffJournalGenerationGcPlan plan;
  const auto planned=plan_from_directories(checkpoint_directory,log_segment_directory,
   maximum_candidates,manifests,checkpoints,segments,coordination_lock,plan);
  if(planned!=RegionHandoffJournalGenerationGcPlanResult::Ready)return planned;
#ifdef _WIN32
  const auto remove_one=[](const std::filesystem::path& directory,std::uint64_t generation,bool checkpoint)->bool {
   const auto filename=checkpoint
    ? L"checkpoint-"+std::to_wstring(generation)+L".dwhc"
    : L"log-segment-"+std::to_wstring(generation)+L".dwhl";
   const auto path=directory/filename;
   HANDLE file=CreateFileW(path.c_str(),DELETE|FILE_READ_ATTRIBUTES,
    FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,
    FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
   if(file==INVALID_HANDLE_VALUE)return false;
   FILE_ATTRIBUTE_TAG_INFO attributes{};
   FILE_STANDARD_INFO standard{};
   const bool valid=GetFileType(file)==FILE_TYPE_DISK&&
    GetFileInformationByHandleEx(file,FileAttributeTagInfo,&attributes,sizeof(attributes))!=0&&
    (attributes.FileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)==0&&
    GetFileInformationByHandleEx(file,FileStandardInfo,&standard,sizeof(standard))!=0&&
    !standard.Directory;
   FILE_DISPOSITION_INFO disposition{TRUE};
   const bool removed=valid&&SetFileInformationByHandle(file,FileDispositionInfo,
    &disposition,sizeof(disposition))!=0;
   const bool closed=CloseHandle(file)!=0;
   return removed&&closed;
  };
  const auto collected=region_handoff_journal_generation_gc_detail::collect_candidates(
   plan,checkpoint_directory,log_segment_directory,remove_one,completed_plan);
  return collected;
#else
  const auto remove_one=[](const std::filesystem::path& directory,std::uint64_t generation,bool checkpoint)->bool {
   const auto filename=checkpoint
    ? "checkpoint-"+std::to_string(generation)+".dwhc"
    : "log-segment-"+std::to_string(generation)+".dwhl";
   const int directory_fd=file_store_path_detail::open_directory_without_symlinks(directory);
   if(directory_fd<0)return false;
   const int file_fd=::openat(directory_fd,filename.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
   if(file_fd<0){::close(directory_fd);return false;}
   struct stat opened{},named{};
   bool valid=::fstat(file_fd,&opened)==0&&S_ISREG(opened.st_mode)&&
    ::fstatat(directory_fd,filename.c_str(),&named,AT_SYMLINK_NOFOLLOW)==0&&
    S_ISREG(named.st_mode)&&opened.st_dev==named.st_dev&&opened.st_ino==named.st_ino;
   const bool closed=::close(file_fd)==0;
   const bool removed=valid&&closed&&::unlinkat(directory_fd,filename.c_str(),0)==0;
   const bool durable=removed&&::fsync(directory_fd)==0;
   const bool dir_closed=::close(directory_fd)==0;
   return durable&&dir_closed;
  };
  const auto collected=region_handoff_journal_generation_gc_detail::collect_candidates(
   plan,checkpoint_directory,log_segment_directory,remove_one,completed_plan);
  return collected;
#endif
  return RegionHandoffJournalGenerationGcPlanResult::Collected;
 }
 static RegionHandoffJournalGenerationGcPlanResult plan(
  const RegionHandoffJournalGenerationGcInventory& inventory,std::size_t maximum_candidates,
  const FileRegionHandoffJournalManifestStore& manifests,
  const FileRegionHandoffJournalCheckpointStore& checkpoints,
  const FileRegionHandoffJournalLogSegmentStore& segments,
  const FileRegionHandoffJournalCoordinationLock& coordination_lock,
  RegionHandoffJournalGenerationGcPlan& out) {
  out={};
  auto local_transaction=coordination_lock.acquire_local_transaction();
  if(!coordination_lock.owns_lock())return RegionHandoffJournalGenerationGcPlanResult::LockNotHeld;
  if(inventory.checkpoint_generations.size()>maximum_candidates||
     inventory.log_segment_generations.size()>maximum_candidates)
   return RegionHandoffJournalGenerationGcPlanResult::InvalidInventory;
  std::optional<RegionHandoffJournalManifest> active,previous;
  const auto loaded=manifests.load_for_maintenance(active,previous,coordination_lock);
  if(loaded==RegionHandoffJournalManifestMaintenanceLoadResult::LockNotHeld)
   return RegionHandoffJournalGenerationGcPlanResult::LockNotHeld;
  if(loaded==RegionHandoffJournalManifestMaintenanceLoadResult::IoError)
   return RegionHandoffJournalGenerationGcPlanResult::IoError;
  if(loaded!=RegionHandoffJournalManifestMaintenanceLoadResult::Loaded||!active)
   return RegionHandoffJournalGenerationGcPlanResult::InvalidManifest;
  const auto active_validation=
   region_handoff_journal_generation_gc_detail::validate_retained_generation(*active,checkpoints,segments);
  const auto previous_validation=previous
   ? region_handoff_journal_generation_gc_detail::validate_retained_generation(*previous,checkpoints,segments)
   : FileRegionHandoffJournalLoadResult::Loaded;
  if(active_validation==FileRegionHandoffJournalLoadResult::IoError||
     previous_validation==FileRegionHandoffJournalLoadResult::IoError)
   return RegionHandoffJournalGenerationGcPlanResult::IoError;
  if(active_validation!=FileRegionHandoffJournalLoadResult::Loaded||
     previous_validation!=FileRegionHandoffJournalLoadResult::Loaded)
   return RegionHandoffJournalGenerationGcPlanResult::InvalidRetainedGeneration;
  std::vector<std::uint64_t> protected_checkpoints{active->checkpoint_generation};
  std::vector<std::uint64_t> protected_segments{active->log_generation};
  if(previous){protected_checkpoints.push_back(previous->checkpoint_generation);
               protected_segments.push_back(previous->log_generation);}
  std::sort(protected_checkpoints.begin(),protected_checkpoints.end());
  std::sort(protected_segments.begin(),protected_segments.end());
  RegionHandoffJournalGenerationGcPlan staged;
  if(!region_handoff_journal_generation_gc_detail::filter_candidates(inventory.checkpoint_generations,
      protected_checkpoints,maximum_candidates,staged.obsolete_checkpoint_generations)||
     !region_handoff_journal_generation_gc_detail::filter_candidates(inventory.log_segment_generations,
      protected_segments,maximum_candidates,staged.obsolete_log_segment_generations))
   return RegionHandoffJournalGenerationGcPlanResult::InvalidInventory;
  out=std::move(staged);
  return RegionHandoffJournalGenerationGcPlanResult::Ready;
}
};
} // namespace dwe::world
