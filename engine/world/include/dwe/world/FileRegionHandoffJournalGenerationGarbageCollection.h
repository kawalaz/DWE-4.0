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
 Ready, InvalidInventory, LockNotHeld, InvalidManifest, IoError, InvalidRetainedGeneration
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
