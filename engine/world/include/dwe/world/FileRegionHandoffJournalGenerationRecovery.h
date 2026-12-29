#pragma once
#include "dwe/world/FileRegionHandoffJournalCheckpointStore.h"
#include "dwe/world/FileRegionHandoffJournalActiveSegmentStore.h"
#include "dwe/world/FileRegionHandoffJournalLogSegmentStore.h"
#include "dwe/world/FileRegionHandoffJournalManifestStore.h"
#include "dwe/world/FileRegionHandoffJournalCoordinationLock.h"
#include <cstddef>
#include <cstdint>
#include <utility>
#include <type_traits>
#include <vector>
namespace dwe::world {
enum class RegionHandoffJournalGenerationRecoveryResult : std::uint8_t {
 RecoveredActive, RecoveredPrevious, NoManifest, InvalidManifest, NoRecoverableGeneration, LockNotHeld, Indeterminate
};
namespace region_handoff_generation_recovery_detail {
class SegmentSuffixStore final : public IRegionHandoffJournalStore {
public:
 explicit SegmentSuffixStore(const RegionHandoffJournalLogSegment& segment) {
  records_.reserve(segment.records.size());
  for(const auto& record:segment.records) {
   auto bytes=RegionHandoffJournalCodec::encode(record);
   if(!bytes){valid_=false;records_.clear();return;}
   records_.push_back(std::move(*bytes));
  }
 }
 RegionHandoffJournalAppendResult append_and_flush(
     std::span<const std::uint8_t>,
     const FileRegionHandoffJournalCoordinationLock* = nullptr) override {
  return RegionHandoffJournalAppendResult::NotWritten;
 }
 bool read_all(std::vector<std::vector<std::uint8_t>>& out) override {
  if(!valid_)return false;out=records_;return true;
 }
private:
 std::vector<std::vector<std::uint8_t>> records_;
 bool valid_{true};
};
}
// Caller must hold the exclusive cross-process journal/recovery lock. Recovery
// stages each candidate and replaces the live journal only after full validation.
class FileRegionHandoffJournalGenerationRecovery final {
public:
 static RegionHandoffJournalGenerationRecoveryResult recover(
  RegionHandoffJournal& journal,
  const FileRegionHandoffJournalManifestStore& manifests,
  const FileRegionHandoffJournalCheckpointStore& checkpoints,
  const FileRegionHandoffJournalLogSegmentStore& segments,
  const FileRegionHandoffJournalCoordinationLock& coordination_lock) {
  // Serialize recovery with append and rotation in this process. Keep the
  // gate through candidate validation and the final journal state replacement.
  auto local_transaction=coordination_lock.acquire_local_transaction();
  if(!coordination_lock.owns_lock())
   return RegionHandoffJournalGenerationRecoveryResult::LockNotHeld;
  std::vector<RegionHandoffJournalManifest> candidates;
  std::size_t active_candidate_count=0;
  const auto manifest_result=manifests.load_candidates_result(candidates,&active_candidate_count);
  if(manifest_result==FileRegionHandoffJournalLoadResult::IoError)
   return RegionHandoffJournalGenerationRecoveryResult::Indeterminate;
  if(manifest_result==FileRegionHandoffJournalLoadResult::Missing)
   return RegionHandoffJournalGenerationRecoveryResult::NoManifest;
  if(manifest_result==FileRegionHandoffJournalLoadResult::InvalidData)
   return RegionHandoffJournalGenerationRecoveryResult::InvalidManifest;
  if(manifest_result!=FileRegionHandoffJournalLoadResult::Loaded)
   return RegionHandoffJournalGenerationRecoveryResult::Indeterminate;
  for(std::size_t index=0;index<candidates.size();++index) {
   const auto& manifest=candidates[index];
   RegionHandoffJournalCheckpoint checkpoint;
   const auto checkpoint_result=checkpoints.load_result(manifest.checkpoint_generation,checkpoint);
   if(checkpoint_result==FileRegionHandoffJournalLoadResult::IoError)
    return RegionHandoffJournalGenerationRecoveryResult::Indeterminate;
   if(checkpoint_result!=FileRegionHandoffJournalLoadResult::Loaded||
      checkpoint.last_global_sequence!=manifest.base_sequence)continue;
   const auto checkpoint_bytes=RegionHandoffJournalCheckpointCodec::encode(checkpoint);
   if(!checkpoint_bytes||
      region_handoff_journal_detail::checksum(*checkpoint_bytes)!=manifest.checkpoint_digest)continue;
   RegionHandoffJournalLogSegment segment;
   const auto segment_result=segments.load_result(manifest.log_generation,manifest.base_sequence,
                     manifest.log_segment_digest,segment);
   if(segment_result==FileRegionHandoffJournalLoadResult::IoError)
    return RegionHandoffJournalGenerationRecoveryResult::Indeterminate;
   if(segment_result!=FileRegionHandoffJournalLoadResult::Loaded)continue;
   region_handoff_generation_recovery_detail::SegmentSuffixStore suffix(segment);
   RegionHandoffJournal staged;
   if(!staged.recover_from_checkpoint(checkpoint,suffix))continue;
   journal=std::move(staged);
   return index<active_candidate_count?RegionHandoffJournalGenerationRecoveryResult::RecoveredActive:
                                        RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious;
  }
  return RegionHandoffJournalGenerationRecoveryResult::NoRecoverableGeneration;
 }
 // Recover a committed generation whose immutable log image is the empty
 // rotation boundary and whose post-checkpoint suffix lives in the mutable
 // active DWHL file. The immutable image still authenticates the manifest's
 // generation/base identity; the active file supplies the live suffix.
 template <typename ActiveSegmentResolver>
  requires std::is_invocable_r_v<const FileRegionHandoffJournalActiveSegmentStore*,
                                  ActiveSegmentResolver&, std::uint64_t>
 static RegionHandoffJournalGenerationRecoveryResult recover_active(
  RegionHandoffJournal& journal,
  const FileRegionHandoffJournalManifestStore& manifests,
  const FileRegionHandoffJournalCheckpointStore& checkpoints,
  const FileRegionHandoffJournalLogSegmentStore& sealed_segments,
  ActiveSegmentResolver&& active_segment_for_generation,
  const FileRegionHandoffJournalCoordinationLock& coordination_lock) {
  // Keep the process-local gate for the entire active-suffix validation and
  // journal replacement, not merely for the initial lock-ownership check.
  auto local_transaction=coordination_lock.acquire_local_transaction();
  if(!coordination_lock.owns_lock())
   return RegionHandoffJournalGenerationRecoveryResult::LockNotHeld;
  std::vector<RegionHandoffJournalManifest> candidates;
  std::size_t active_candidate_count=0;
  const auto manifest_result=manifests.load_candidates_result(candidates,&active_candidate_count);
  if(manifest_result==FileRegionHandoffJournalLoadResult::IoError)
   return RegionHandoffJournalGenerationRecoveryResult::Indeterminate;
  if(manifest_result==FileRegionHandoffJournalLoadResult::Missing)
   return RegionHandoffJournalGenerationRecoveryResult::NoManifest;
  if(manifest_result==FileRegionHandoffJournalLoadResult::InvalidData)
   return RegionHandoffJournalGenerationRecoveryResult::InvalidManifest;
  if(manifest_result!=FileRegionHandoffJournalLoadResult::Loaded)
   return RegionHandoffJournalGenerationRecoveryResult::Indeterminate;
  for(std::size_t index=0;index<candidates.size();++index) {
   const auto& manifest=candidates[index];
   RegionHandoffJournalCheckpoint checkpoint;
   const auto checkpoint_result=checkpoints.load_result(manifest.checkpoint_generation,checkpoint);
   if(checkpoint_result==FileRegionHandoffJournalLoadResult::IoError)
    return RegionHandoffJournalGenerationRecoveryResult::Indeterminate;
   if(checkpoint_result!=FileRegionHandoffJournalLoadResult::Loaded||
      checkpoint.last_global_sequence!=manifest.base_sequence)continue;
   const auto checkpoint_bytes=RegionHandoffJournalCheckpointCodec::encode(checkpoint);
   if(!checkpoint_bytes||
      region_handoff_journal_detail::checksum(*checkpoint_bytes)!=manifest.checkpoint_digest)continue;
   RegionHandoffJournalLogSegment sealed;
   const auto sealed_result=sealed_segments.load_result(
    manifest.log_generation,manifest.base_sequence,manifest.log_segment_digest,sealed);
   if(sealed_result==FileRegionHandoffJournalLoadResult::IoError)
    return RegionHandoffJournalGenerationRecoveryResult::Indeterminate;
   if(sealed_result!=FileRegionHandoffJournalLoadResult::Loaded||!sealed.records.empty())continue;
   const auto* active_segment=active_segment_for_generation(manifest.log_generation);
   if(active_segment==nullptr)continue;
   RegionHandoffJournalLogSegment active;
   const auto active_result=active_segment->load(
    manifest.log_generation,manifest.base_sequence,active,coordination_lock);
   if(active_result==FileRegionHandoffJournalLoadResult::IoError)
    return RegionHandoffJournalGenerationRecoveryResult::Indeterminate;
   if(active_result!=FileRegionHandoffJournalLoadResult::Loaded)continue;
   region_handoff_generation_recovery_detail::SegmentSuffixStore suffix(active);
   RegionHandoffJournal staged;
   if(!staged.recover_from_checkpoint(checkpoint,suffix))continue;
   journal=std::move(staged);
   return index<active_candidate_count?RegionHandoffJournalGenerationRecoveryResult::RecoveredActive:
                                        RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious;
  }
  return RegionHandoffJournalGenerationRecoveryResult::NoRecoverableGeneration;
 }

 // Convenience overload for deployments with one configured active generation.
 // Multi-generation recovery should provide a resolver keyed by manifest generation
 // so a previous manifest can open its own retained mutable segment.
 static RegionHandoffJournalGenerationRecoveryResult recover_active(
  RegionHandoffJournal& journal,
  const FileRegionHandoffJournalManifestStore& manifests,
  const FileRegionHandoffJournalCheckpointStore& checkpoints,
  const FileRegionHandoffJournalLogSegmentStore& sealed_segments,
  const FileRegionHandoffJournalActiveSegmentStore& active_segment,
  const FileRegionHandoffJournalCoordinationLock& coordination_lock) {
  return recover_active(journal,manifests,checkpoints,sealed_segments,
   [&active_segment](std::uint64_t)->const FileRegionHandoffJournalActiveSegmentStore* {
    return &active_segment;
   },coordination_lock);
 }

};
} // namespace dwe::world
