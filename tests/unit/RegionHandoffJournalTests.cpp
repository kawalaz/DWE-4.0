#include "dwe/world/RegionStateTransferFileStore.h"
#include "dwe/world/RegionHandoffJournal.h"
#include "dwe/world/FileRegionHandoffJournalStore.h"
#include "dwe/world/FileRegionHandoffJournalCoordinationLock.h"
#include "dwe/world/FileRegionHandoffJournalCheckpointStore.h"
#include "dwe/world/RegionHandoffJournalManifest.h"
#include "dwe/world/RegionHandoffJournalLogSegment.h"
#include "dwe/world/FileRegionHandoffJournalManifestStore.h"
#include "dwe/world/FileRegionHandoffJournalLogSegmentStore.h"
#include "dwe/world/FileRegionHandoffJournalActiveSegmentStore.h"
#include "dwe/world/FileRegionHandoffJournalActiveSegmentAdapter.h"
#include "dwe/world/FileStorePathSafety.h"
#include "dwe/world/FileRegionHandoffJournalGenerationRecovery.h"
#include "dwe/world/FileRegionHandoffJournalGenerationPublisher.h"
#include "dwe/world/FileRegionHandoffJournalRotation.h"
#include "dwe/world/FileRegionHandoffJournalV1Migration.h"
#include "dwe/world/FileRegionHandoffJournalGenerationGarbageCollection.h"
#include "dwe/world/FileRegionHandoffJournalGenerationInventory.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
using namespace dwe::world;
class MemoryStore final:public IRegionHandoffJournalStore{
public:
 RegionHandoffJournalAppendResult append_and_flush(
     std::span<const std::uint8_t> b,
     const FileRegionHandoffJournalCoordinationLock* = nullptr)override{
    if(outcome==RegionHandoffJournalAppendResult::NotWritten)return outcome;
    records.emplace_back(b.begin(),b.end());
    return outcome;
 }
 bool read_all(std::vector<std::vector<std::uint8_t>>& out)override{++read_calls;if(!read_ok)return false;out=records;return true;}
 std::vector<std::vector<std::uint8_t>> records;std::size_t read_calls{};bool read_ok{true};RegionHandoffJournalAppendResult outcome{RegionHandoffJournalAppendResult::Durable};
};

struct FailingCheckpointPublisher {
 const FileRegionHandoffJournalCheckpointStore& store; bool fail{}; bool indeterminate{}; int* calls{};
 RegionHandoffJournalCheckpointStoreResult publish(const RegionHandoffJournalCheckpoint& value,
  const FileRegionHandoffJournalCoordinationLock& lock) const {
  if(calls) ++*calls;
  return indeterminate?RegionHandoffJournalCheckpointStoreResult::Indeterminate:
         (fail?RegionHandoffJournalCheckpointStoreResult::IoError:store.publish(value,lock));
 }
};
struct FailingLogSegmentPublisher {
 const FileRegionHandoffJournalLogSegmentStore& store; bool fail{}; bool indeterminate{}; int* calls{};
 RegionHandoffJournalLogSegmentStoreResult publish(const RegionHandoffJournalLogSegment& value,
  const FileRegionHandoffJournalCoordinationLock& lock) const {
  if(calls) ++*calls;
  return indeterminate?RegionHandoffJournalLogSegmentStoreResult::Indeterminate:
         (fail?RegionHandoffJournalLogSegmentStoreResult::IoError:store.publish(value,lock));
 }
};
struct FailingManifestPublisher {
 const FileRegionHandoffJournalManifestStore& store; bool fail{}; bool indeterminate{}; int* calls{};
 RegionHandoffJournalManifestStoreResult publish(const RegionHandoffJournalManifest& value,
  const FileRegionHandoffJournalCoordinationLock& lock) const {
  if(calls) ++*calls;
  return indeterminate?RegionHandoffJournalManifestStoreResult::Indeterminate:
         (fail?RegionHandoffJournalManifestStoreResult::IoError:store.publish(value,lock));
 }
};

struct BlockingManifestPublisher {
 const FileRegionHandoffJournalManifestStore& store;
 std::atomic<bool>& entered;
 std::atomic<bool>& release;
 RegionHandoffJournalManifestStoreResult publish(
  const RegionHandoffJournalManifest& value,
  const FileRegionHandoffJournalCoordinationLock& lock) const {
  entered.store(true,std::memory_order_release);
  while(!release.load(std::memory_order_acquire)) std::this_thread::yield();
  return store.publish(value,lock);
 }
};

struct PublisherOnlyManifestPublisher {
 RegionHandoffJournalManifestStoreResult publish(
  const RegionHandoffJournalManifest&,
  const FileRegionHandoffJournalCoordinationLock&) const {
  return RegionHandoffJournalManifestStoreResult::Indeterminate;
 }
};

struct CommitThenIndeterminateManifestPublisher {
 const FileRegionHandoffJournalManifestStore& store;
 RegionHandoffJournalManifestStoreResult publish(const RegionHandoffJournalManifest& value,
  const FileRegionHandoffJournalCoordinationLock& lock) const {
  const auto result=store.publish(value,lock);
  return result==RegionHandoffJournalManifestStoreResult::Durable||
         result==RegionHandoffJournalManifestStoreResult::AlreadyCurrent
      ? RegionHandoffJournalManifestStoreResult::Indeterminate : result;
 }
};
struct CommitThenRemoveActiveManifestPublisher {
 const FileRegionHandoffJournalManifestStore& store;
 std::filesystem::path active_path;
 bool* removed{};
 RegionHandoffJournalManifestStoreResult publish(const RegionHandoffJournalManifest& value,
  const FileRegionHandoffJournalCoordinationLock& lock) const {
  const auto result=store.publish(value,lock);
  if(result==RegionHandoffJournalManifestStoreResult::Durable) {
   std::error_code error;
   const bool did_remove=std::filesystem::remove(active_path,error);
   if(removed) *removed=did_remove&&!error;
  }
  return result;
 }
};
struct CommitThenIndeterminateCheckpointPublisher {
 const FileRegionHandoffJournalCheckpointStore& store;
 RegionHandoffJournalCheckpointStoreResult publish(const RegionHandoffJournalCheckpoint& value,
  const FileRegionHandoffJournalCoordinationLock& lock) const {
  const auto result=store.publish(value,lock);
  return result==RegionHandoffJournalCheckpointStoreResult::Durable
      ? RegionHandoffJournalCheckpointStoreResult::Indeterminate : result;
 }
};
struct CommitThenIndeterminateLogSegmentPublisher {
 const FileRegionHandoffJournalLogSegmentStore& store;
 RegionHandoffJournalLogSegmentStoreResult publish(const RegionHandoffJournalLogSegment& value,
  const FileRegionHandoffJournalCoordinationLock& lock) const {
  const auto result=store.publish(value,lock);
  return result==RegionHandoffJournalLogSegmentStoreResult::Durable
      ? RegionHandoffJournalLogSegmentStoreResult::Indeterminate : result;
 }
};

int main(){
 int failures=0;auto check=[&](bool v,const char* m){if(!v){std::cerr<<"FAIL: "<<m<<'\n';++failures;}};
 // Partial GC failure must not publish the planned candidates as completed.
 {
  RegionHandoffJournalGenerationGcPlan intended;
  intended.obsolete_checkpoint_generations={11,12};
  intended.obsolete_log_segment_generations={21};
  RegionHandoffJournalGenerationGcPlan completed;
  completed.obsolete_checkpoint_generations={999};
  int attempts=0;
  const auto result=region_handoff_journal_generation_gc_detail::collect_candidates(
   intended,"checkpoints","segments",
   [&](const std::filesystem::path&,std::uint64_t,bool) {
    ++attempts;
    return attempts==1;
   },&completed);
  check(result==RegionHandoffJournalGenerationGcPlanResult::Indeterminate&&attempts==2&&
        completed.obsolete_checkpoint_generations.empty()&&
        completed.obsolete_log_segment_generations.empty(),
        "partial GC deletion failure leaves completed plan empty for re-inventory");
  const auto success=region_handoff_journal_generation_gc_detail::collect_candidates(
   intended,"checkpoints","segments",
   [](const std::filesystem::path&,std::uint64_t,bool){return true;},&completed);
  check(success==RegionHandoffJournalGenerationGcPlanResult::Collected&&
        completed.obsolete_checkpoint_generations==intended.obsolete_checkpoint_generations&&
        completed.obsolete_log_segment_generations==intended.obsolete_log_segment_generations,
        "publish GC completion plan only after every candidate succeeds");
 }
 // Dry-run GC candidate filtering is bounded, deterministic and protects retained IDs.
 {
  std::vector<std::uint64_t> obsolete;
  const bool duplicate=region_handoff_journal_generation_gc_detail::filter_candidates(
   {9,3,7,3},{3,7},8,obsolete);
  check(!duplicate&&obsolete.empty(),"reject duplicate IDs in GC inventory");
  const bool oversized=region_handoff_journal_generation_gc_detail::filter_candidates(
   {9,3,7},{3,7},2,obsolete);
  check(!oversized&&obsolete.empty(),"reject GC inventory above configured bound");
  const bool valid=region_handoff_journal_generation_gc_detail::filter_candidates(
   {9,3,7},{3,7},3,obsolete);
  check(valid&&obsolete.size()==1&&obsolete.front()==9,
        "dry-run GC excludes active and previous retained generations");
 }
 // Immutable generation inventory accepts only canonical regular-file candidates.
 const auto inventory_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-generation-inventory-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto checkpoint_inventory=inventory_root/"checkpoints";
 const auto segment_inventory=inventory_root/"segments";
 std::filesystem::create_directories(checkpoint_inventory);
 std::filesystem::create_directories(segment_inventory);
 auto touch=[](const std::filesystem::path& path) {
  std::ofstream file(path,std::ios::binary|std::ios::trunc);
  file<<"fixture";
 };
 touch(checkpoint_inventory/"checkpoint-9.dwhc");
 touch(checkpoint_inventory/"checkpoint-2.dwhc");
 touch(checkpoint_inventory/"checkpoint-01.dwhc.tmp");
 touch(checkpoint_inventory/"manifest.active.dwhm");
 touch(checkpoint_inventory/"legacy.dwhj");
 touch(checkpoint_inventory/"active.dwhl");
 touch(segment_inventory/"log-segment-17.dwhl");
 touch(segment_inventory/"log-segment-4.dwhl");
 touch(segment_inventory/"log-segment-4.dwhl.tmp");
 std::vector<std::uint64_t> discovered{999};
 check(FileRegionHandoffJournalGenerationInventory::enumerate_checkpoints(
        checkpoint_inventory,8,discovered)==
        RegionHandoffJournalGenerationInventoryResult::Loaded&&
       discovered==std::vector<std::uint64_t>({2,9}),
       "inventory returns sorted canonical checkpoint generations and ignores unrelated files");
 check(FileRegionHandoffJournalGenerationInventory::enumerate_log_segments(
        segment_inventory,8,discovered)==
        RegionHandoffJournalGenerationInventoryResult::Loaded&&
       discovered==std::vector<std::uint64_t>({4,17}),
       "inventory returns sorted canonical immutable log generations");
 check(FileRegionHandoffJournalGenerationInventory::enumerate_checkpoints(
        checkpoint_inventory,1,discovered)==
        RegionHandoffJournalGenerationInventoryResult::TooManyCandidates&&
       discovered.empty(),
       "inventory enforces candidate bound and clears partial output");
 touch(checkpoint_inventory/"checkpoint-0.dwhc");
 check(FileRegionHandoffJournalGenerationInventory::enumerate_checkpoints(
        checkpoint_inventory,8,discovered)==
        RegionHandoffJournalGenerationInventoryResult::InvalidCandidate&&
       discovered.empty(),
       "inventory rejects zero checkpoint generation and clears output");
 std::filesystem::remove(checkpoint_inventory/"checkpoint-0.dwhc");
 touch(checkpoint_inventory/"checkpoint-01.dwhc");
 check(FileRegionHandoffJournalGenerationInventory::enumerate_checkpoints(
        checkpoint_inventory,8,discovered)==
        RegionHandoffJournalGenerationInventoryResult::InvalidCandidate,
       "inventory rejects non-canonical leading-zero generation names");
 std::filesystem::remove(checkpoint_inventory/"checkpoint-01.dwhc");
 touch(checkpoint_inventory/"checkpoint-18446744073709551616.dwhc");
 check(FileRegionHandoffJournalGenerationInventory::enumerate_checkpoints(
        checkpoint_inventory,8,discovered)==
        RegionHandoffJournalGenerationInventoryResult::InvalidCandidate,
       "inventory rejects generation values outside uint64 range");
 std::filesystem::remove(checkpoint_inventory/"checkpoint-18446744073709551616.dwhc");
 touch(checkpoint_inventory/"checkpoint-invalid.dwhc");
 check(FileRegionHandoffJournalGenerationInventory::enumerate_checkpoints(
        checkpoint_inventory,8,discovered)==
        RegionHandoffJournalGenerationInventoryResult::InvalidCandidate,
       "inventory rejects malformed names with candidate prefix and suffix");
 std::filesystem::remove(checkpoint_inventory/"checkpoint-invalid.dwhc");
#ifdef _WIN32
 std::error_code inventory_link_error;
 std::filesystem::create_directory_symlink(segment_inventory,checkpoint_inventory/"checkpoint-12.dwhc",
                                           inventory_link_error);
 if(!inventory_link_error) {
  check(FileRegionHandoffJournalGenerationInventory::enumerate_checkpoints(
         checkpoint_inventory,8,discovered)==
         RegionHandoffJournalGenerationInventoryResult::InvalidCandidate&&
        discovered.empty(),
        "inventory rejects directory symlink candidates on Windows");
  std::filesystem::remove(checkpoint_inventory/"checkpoint-12.dwhc",inventory_link_error);
 }
#else
 std::error_code inventory_link_error;
 std::filesystem::create_symlink(segment_inventory/"log-segment-4.dwhl",
                                 checkpoint_inventory/"checkpoint-12.dwhc",inventory_link_error);
 if(!inventory_link_error) {
  check(FileRegionHandoffJournalGenerationInventory::enumerate_checkpoints(
         checkpoint_inventory,8,discovered)==
         RegionHandoffJournalGenerationInventoryResult::InvalidCandidate&&
        discovered.empty(),
        "inventory rejects symlink candidates without following them");
  std::filesystem::remove(checkpoint_inventory/"checkpoint-12.dwhc",inventory_link_error);
 }
#endif
 check(FileRegionHandoffJournalGenerationInventory::enumerate_checkpoints(
        inventory_root/"missing",8,discovered)==
        RegionHandoffJournalGenerationInventoryResult::InvalidDirectory&&
       discovered.empty(),
       "inventory rejects missing directory and clears output");
 std::error_code inventory_cleanup_error;
 std::filesystem::remove_all(inventory_root,inventory_cleanup_error);
 check(!inventory_cleanup_error,"remove generation inventory test directory");

 // Active DWHL files persist the header once and append one contiguous record at a time.
 const auto active_segment_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-active-segment-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  constexpr std::uint64_t active_generation=41, active_base=0;
  constexpr auto header_bytes=RegionHandoffJournalLogSegmentCodec::header_size();
  constexpr auto record_bytes=region_handoff_journal_detail::encoded_bytes;
  FileRegionHandoffJournalActiveSegmentStore active_store(
   active_segment_root/"active.dwhl",header_bytes+record_bytes);
  FileRegionHandoffJournalCoordinationLock active_lock(active_segment_root/"journal.lock");
  check(active_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire coordination lock for active segment append");
  check(active_store.initialize(active_generation,active_base,active_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "initialize active segment with durable DWHL header");
  check(active_store.initialize(active_generation,active_base,active_lock)==
        FileRegionHandoffJournalActiveSegmentResult::AlreadyInitialized,
        "accept idempotent initialization only for the exact empty segment header");
  check(active_store.initialize(active_generation+1,active_base,active_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Conflict,
        "reject active segment generation identity changes");
  RegionHandoffJournalRecord first;
  first.sequence=1;first.transfer_id=4101;first.region={7};first.source={10};
  first.target={20};first.source_epoch=12;
  check(active_store.append(active_generation,active_base,first,1,active_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "durably append first active segment record");
  RegionHandoffJournalRecord second=first;
  second.sequence=2;second.transfer_id=4102;
  check(active_store.append(active_generation,active_base,second,3,active_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Conflict,
        "reject active segment sequence gap without appending");
  check(active_store.append(active_generation,active_base,second,2,active_lock)==
        FileRegionHandoffJournalActiveSegmentResult::CapacityExceeded,
        "reject append that exceeds active segment byte capacity");
  RegionHandoffJournalLogSegment loaded_active;
  check(active_store.load(active_generation,active_base,loaded_active,active_lock)==
        FileRegionHandoffJournalLoadResult::Loaded&&loaded_active.records.size()==1&&
        loaded_active.records.front().sequence==1,
        "load and validate the durable active segment");
  check(active_store.append(active_generation,active_base,second,2,active_lock)==
        FileRegionHandoffJournalActiveSegmentResult::CapacityExceeded,
        "capacity rejection leaves the active segment readable");
  FileRegionHandoffJournalActiveSegmentStore reopened_active(
   active_segment_root/"active.dwhl",header_bytes+record_bytes*2);
  check(reopened_active.append(active_generation,active_base,second,2,active_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "reopened active writer appends using the durable segment tail");
  check(reopened_active.load(active_generation,active_base,loaded_active,active_lock)==
        FileRegionHandoffJournalLoadResult::Loaded&&loaded_active.records.size()==2&&
        loaded_active.records.back().sequence==2,
        "reopened active segment validates the complete contiguous suffix");
  {
   std::fstream file(active_segment_root/"active.dwhl",
                     std::ios::binary|std::ios::in|std::ios::out);
   file.seekg(-1,std::ios::end);
   char value{};
   file.read(&value,1);
   value=static_cast<char>(value^0x01);
   file.seekp(-1,std::ios::end);
   file.write(&value,1);
   file.flush();
  }
  check(reopened_active.load(active_generation,active_base,loaded_active,active_lock)==
        FileRegionHandoffJournalLoadResult::InvalidData,
        "reject active segment with a corrupted record checksum");
 }
 std::error_code active_segment_cleanup_error;
 std::filesystem::remove_all(active_segment_root,active_segment_cleanup_error);
 check(!active_segment_cleanup_error,"remove active segment test directory");

 // The adapter lets the journal state machine append to a checkpoint-based
 // mutable segment without treating the suffix as a legacy sequence-1 file.
 const auto active_adapter_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-active-adapter-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  constexpr std::uint64_t adapter_generation=42, adapter_base=8;
  FileRegionHandoffJournalActiveSegmentStore adapter_segment(
   active_adapter_root/"active.dwhl");
  FileRegionHandoffJournalCoordinationLock adapter_lock(active_adapter_root/"journal.lock");
  check(adapter_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for checkpoint active-segment adapter");
  check(adapter_segment.initialize(adapter_generation,adapter_base,adapter_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "initialize checkpoint-based active segment");
  RegionHandoffJournalRecord checkpoint_record;
  checkpoint_record.sequence=adapter_base;
  checkpoint_record.transfer_id=4201;
  checkpoint_record.region={7};checkpoint_record.source={10};
  checkpoint_record.target={20};checkpoint_record.source_epoch=12;
  RegionHandoffJournalCheckpoint adapter_checkpoint{
   adapter_generation,adapter_base,{checkpoint_record}};
  FileRegionHandoffJournalActiveSegmentAdapter adapter(
   adapter_segment,adapter_generation,adapter_base,adapter_lock);
  RegionHandoffJournal adapter_journal;
  check(adapter_journal.recover_from_checkpoint(adapter_checkpoint,adapter)&&
        adapter_journal.next_sequence()==adapter_base+1&&
        adapter_journal.transfer_count()==1,
        "recover journal from checkpoint and empty active segment adapter");
  auto first_active_append=checkpoint_record;
  first_active_append.sequence=0;
  first_active_append.transfer_id=4202;
  check(adapter_journal.append(adapter,first_active_append,&adapter_lock)&&
        adapter_journal.next_sequence()==adapter_base+2&&
        adapter_journal.latest(4202,{7},{10},{20},12).has_value(),
        "append through journal API into checkpoint-based active segment");
  auto second_active_append=first_active_append;
  second_active_append.sequence=0;
  second_active_append.transfer_id=4203;
  check(adapter_journal.append(adapter,second_active_append,&adapter_lock)&&
        adapter_journal.next_sequence()==adapter_base+3,
        "append consecutive record through active segment adapter");
  RegionHandoffJournalLogSegment adapter_loaded;
  check(adapter_segment.load(adapter_generation,adapter_base,adapter_loaded,adapter_lock)==
        FileRegionHandoffJournalLoadResult::Loaded&&adapter_loaded.records.size()==2&&
        adapter_loaded.records[0].sequence==adapter_base+1&&
        adapter_loaded.records[1].sequence==adapter_base+2,
        "verify adapter persists contiguous checkpoint suffix records");
 }
 std::error_code active_adapter_cleanup_error;
 std::filesystem::remove_all(active_adapter_root,active_adapter_cleanup_error);

 // Rebinding the live writer is permitted only to a validated generation under
 // the exact journal lock; subsequent appends must not touch the old file.
 const auto adapter_rotation_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-adapter-rotation-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCoordinationLock rotation_lock(adapter_rotation_root/"journal.lock");
  check(rotation_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for active adapter generation switch");
  FileRegionHandoffJournalActiveSegmentStore old_segment(adapter_rotation_root/"active-old.dwhl");
  FileRegionHandoffJournalActiveSegmentStore new_segment(adapter_rotation_root/"active-new.dwhl");
  constexpr std::uint64_t old_generation=71, new_generation=72;
  check(old_segment.initialize(old_generation,0,rotation_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "initialize old active segment for adapter switch");
  FileRegionHandoffJournalActiveSegmentAdapter switching_adapter(
   old_segment,old_generation,0,rotation_lock);
  RegionHandoffJournal switching_journal;
  check(switching_journal.recover(switching_adapter),
        "recover old active segment before adapter switch");
  RegionHandoffJournalRecord before_switch;
  before_switch.transfer_id=7101;before_switch.region={7};
  before_switch.source={10};before_switch.target={20};before_switch.source_epoch=12;
  check(switching_journal.append(switching_adapter,before_switch,&rotation_lock),
        "append record before active adapter switch");
  auto next_checkpoint=switching_journal.create_checkpoint(
   new_generation,switching_adapter,rotation_lock);
  check(next_checkpoint.has_value(),"capture checkpoint before active adapter switch");
  const auto next_base=next_checkpoint?next_checkpoint->last_global_sequence:0;
  check(new_segment.initialize(new_generation,next_base,rotation_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "initialize new active segment before adapter switch");
  check(switching_adapter.switch_to(new_segment,new_generation,next_base,rotation_lock),
        "switch adapter to validated new active generation");
  check(next_checkpoint&&switching_journal.recover_from_checkpoint(
         *next_checkpoint,switching_adapter)&&switching_journal.next_sequence()==next_base+1,
        "recover checkpoint through switched active adapter");
  RegionHandoffJournalRecord after_switch;
  after_switch.transfer_id=7102;after_switch.region={7};
  after_switch.source={10};after_switch.target={20};after_switch.source_epoch=12;
  check(switching_journal.append(switching_adapter,after_switch,&rotation_lock)&&
        switching_journal.next_sequence()==next_base+2,
        "append to new generation after adapter switch");
  RegionHandoffJournalLogSegment old_loaded,new_loaded;
  check(old_segment.load(old_generation,0,old_loaded,rotation_lock)==
         FileRegionHandoffJournalLoadResult::Loaded&&old_loaded.records.size()==1&&
        new_segment.load(new_generation,next_base,new_loaded,rotation_lock)==
         FileRegionHandoffJournalLoadResult::Loaded&&new_loaded.records.size()==1&&
        new_loaded.records.front().transfer_id==7102,
        "adapter switch leaves old segment intact and writes only to new segment");
 }
 std::error_code adapter_rotation_cleanup_error;
 std::filesystem::remove_all(adapter_rotation_root,adapter_rotation_cleanup_error);
 check(!adapter_rotation_cleanup_error,"remove active adapter rotation test directory");

 check(!active_adapter_cleanup_error,"remove active segment adapter test directory");



 // End-to-end rotation publishes the manifest before rebinding the live writer.
 const auto rotation_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-rotation-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCoordinationLock rotation_lock(rotation_root/"journal.lock");
  check(rotation_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for coordinated journal rotation");
  FileRegionHandoffJournalCheckpointStore rotation_checkpoints(rotation_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore rotation_sealed(rotation_root/"sealed");
  FileRegionHandoffJournalManifestStore rotation_manifests(rotation_root/"manifests");
  FileRegionHandoffJournalActiveSegmentStore old_active(rotation_root/"active-80.dwhl");
  FileRegionHandoffJournalActiveSegmentStore new_active(rotation_root/"active-81.dwhl");
  check(old_active.initialize(80,0,rotation_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "initialize old active file for coordinated rotation");
  FileRegionHandoffJournalActiveSegmentAdapter writer(old_active,80,0,rotation_lock);
  RegionHandoffJournal journal;
  check(journal.recover(writer),"recover old active file before coordinated rotation");
  RegionHandoffJournalRecord first;
  first.transfer_id=8001;first.region={7};first.source={10};
  first.target={20};first.source_epoch=12;
  check(journal.append(writer,first,&rotation_lock),
        "append source record before coordinated rotation");
  // A second process cannot enter rotation while the active writer owns
  // the journal-wide lock. The rejected attempt must not publish artifacts.
  FileRegionHandoffJournalCoordinationLock competing_lock(rotation_root/"journal.lock");
  check(competing_lock.try_lock_result()==FileRegionHandoffJournalLockResult::Busy&&
        !competing_lock.owns_lock(),
        "competing process cannot acquire the journal lock during rotation");
  check(FileRegionHandoffJournalRotation::rotate(
         journal,writer,new_active,81,rotation_checkpoints,rotation_sealed,
         rotation_manifests,competing_lock)==
        FileRegionHandoffJournalRotationResult::LockNotHeld&&
        journal.next_sequence()==2&&journal.transfer_count()==1,
        "reject competing rotation before checkpoint or manifest mutation");
  std::vector<RegionHandoffJournalManifest> uncommitted_rotation_candidates;
  check(!rotation_manifests.load_candidates(uncommitted_rotation_candidates)&&
        uncommitted_rotation_candidates.empty(),
        "contended rotation leaves manifest recovery view unchanged");
  RegionHandoffJournalLogSegment absent_active_image;
  check(new_active.load(81,1,absent_active_image,rotation_lock)!=
        FileRegionHandoffJournalLoadResult::Loaded,
        "contended rotation does not create the next active segment");

  FileRegionHandoffJournalRotationResult rotation_result=
      FileRegionHandoffJournalRotationResult::InvalidRequest;
  std::atomic<bool> rotation_started{false};
  std::atomic<bool> rotation_finished{false};
  auto held_local_transaction=rotation_lock.acquire_local_transaction();
  std::thread rotation_thread([&] {
    rotation_started.store(true,std::memory_order_release);
    rotation_result=FileRegionHandoffJournalRotation::rotate(
        journal,writer,new_active,81,rotation_checkpoints,rotation_sealed,
        rotation_manifests,rotation_lock);
    rotation_finished.store(true,std::memory_order_release);
  });
  while(!rotation_started.load(std::memory_order_acquire))
    std::this_thread::yield();
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  check(!rotation_finished.load(std::memory_order_acquire),
        "rotation waits for an in-process journal transaction to quiesce");
  held_local_transaction.unlock();
  rotation_thread.join();
  check(rotation_finished.load(std::memory_order_acquire)&&
        rotation_result==FileRegionHandoffJournalRotationResult::Durable,
        "commit coordinated generation rotation after local transaction release");
  RegionHandoffJournalRecord second;
  second.transfer_id=8002;second.region={7};second.source={10};
  second.target={20};second.source_epoch=12;
  check(journal.append(writer,second,&rotation_lock),
        "append after coordinated rotation");
  RegionHandoffJournalLogSegment old_image,new_image;
  check(old_active.load(80,0,old_image,rotation_lock)==
         FileRegionHandoffJournalLoadResult::Loaded&&old_image.records.size()==1&&
        new_active.load(81,1,new_image,rotation_lock)==
         FileRegionHandoffJournalLoadResult::Loaded&&new_image.records.size()==1&&
        new_image.records.front().transfer_id==8002,
        "coordinated rotation routes post-commit appends to new active file");
  RegionHandoffJournal restarted;
  check(FileRegionHandoffJournalGenerationRecovery::recover_active(
         restarted,rotation_manifests,rotation_checkpoints,rotation_sealed,
         new_active,rotation_lock)==
         RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        restarted.next_sequence()==3&&restarted.latest(8001,{7},{10},{20},12).has_value()&&
        restarted.latest(8002,{7},{10},{20},12).has_value(),
        "restart recovery replays checkpoint and new active suffix after rotation");
 }
 std::error_code rotation_cleanup_error;
 std::filesystem::remove_all(rotation_root,rotation_cleanup_error);
 check(!rotation_cleanup_error,"remove coordinated rotation test directory");

 // A pre-commit manifest failure leaves immutable generation-91 artifacts
 // orphaned. The old writer remains usable; retrying with generation 92 must
 // capture every record appended after the failed attempt without rewriting 91.
 const auto rotation_retry_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-rotation-retry-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCoordinationLock retry_lock(rotation_retry_root/"journal.lock");
  check(retry_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for retryable coordinated rotation");
  FileRegionHandoffJournalCheckpointStore retry_checkpoints(rotation_retry_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore retry_sealed(rotation_retry_root/"sealed");
  FileRegionHandoffJournalManifestStore retry_manifests(rotation_retry_root/"manifests");
  FileRegionHandoffJournalActiveSegmentStore retry_old(rotation_retry_root/"active-90.dwhl");
  FileRegionHandoffJournalActiveSegmentStore retry_failed_new(rotation_retry_root/"active-91.dwhl");
  FileRegionHandoffJournalActiveSegmentStore retry_new(rotation_retry_root/"active-92.dwhl");
  check(retry_old.initialize(90,0,retry_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "initialize old active file for retryable rotation");
  FileRegionHandoffJournalActiveSegmentAdapter retry_writer(retry_old,90,0,retry_lock);
  RegionHandoffJournal retry_journal;
  check(retry_journal.recover(retry_writer),"recover old writer before retryable rotation");
  RegionHandoffJournalRecord before_failure;
  before_failure.transfer_id=9001;before_failure.region={7};before_failure.source={10};
  before_failure.target={20};before_failure.source_epoch=12;
  check(retry_journal.append(retry_writer,before_failure,&retry_lock),
        "append initial record before injected rotation failure");
  FailingManifestPublisher fail_rotation_manifest{retry_manifests,true};
  check(FileRegionHandoffJournalRotation::rotate(
         retry_journal,retry_writer,retry_failed_new,91,retry_checkpoints,retry_sealed,
         fail_rotation_manifest,retry_lock)==FileRegionHandoffJournalRotationResult::PublishFailed,
        "report pre-commit manifest failure without switching active writer");
  RegionHandoffJournalRecord during_failure;
  during_failure.transfer_id=9002;during_failure.region={7};during_failure.source={10};
  during_failure.target={20};during_failure.source_epoch=12;
  check(retry_journal.append(retry_writer,during_failure,&retry_lock),
        "continue appending to old active segment after pre-commit failure");
  std::vector<RegionHandoffJournalManifest> retry_candidates;
  check(!retry_manifests.load_candidates(retry_candidates)&&retry_candidates.empty(),
        "failed manifest publication leaves recovery view unchanged");
  check(FileRegionHandoffJournalRotation::rotate(
         retry_journal,retry_writer,retry_new,92,retry_checkpoints,retry_sealed,
         retry_manifests,retry_lock)==FileRegionHandoffJournalRotationResult::Durable,
        "retry rotation under a fresh generation commits accumulated old-segment history");
  RegionHandoffJournalRecord after_retry;
  after_retry.transfer_id=9003;after_retry.region={7};after_retry.source={10};
  after_retry.target={20};after_retry.source_epoch=12;
  check(retry_journal.append(retry_writer,after_retry,&retry_lock),
        "append to fresh active segment after successful retry");
  RegionHandoffJournal recovered_retry;
  check(FileRegionHandoffJournalGenerationRecovery::recover_active(
         recovered_retry,retry_manifests,retry_checkpoints,retry_sealed,
         retry_new,retry_lock)==RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        recovered_retry.next_sequence()==4&&
        recovered_retry.latest(9001,{7},{10},{20},12).has_value()&&
        recovered_retry.latest(9002,{7},{10},{20},12).has_value()&&
        recovered_retry.latest(9003,{7},{10},{20},12).has_value(),
        "restart recovery preserves records across failed generation, retry, and new suffix");
 }
 std::error_code rotation_retry_cleanup_error;
 std::filesystem::remove_all(rotation_retry_root,rotation_retry_cleanup_error);
 check(!rotation_retry_cleanup_error,"remove retryable rotation test directory");

 // An indeterminate manifest commit fences the old writer until explicit recovery.
 const auto rotation_fence_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-rotation-fence-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCoordinationLock fence_lock(rotation_fence_root/"journal.lock");
  check(fence_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for indeterminate rotation append fence");
  FileRegionHandoffJournalCheckpointStore fence_checkpoints(rotation_fence_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore fence_sealed(rotation_fence_root/"sealed");
  FileRegionHandoffJournalManifestStore fence_manifests(rotation_fence_root/"manifests");
  FileRegionHandoffJournalActiveSegmentStore fence_old(rotation_fence_root/"active-110.dwhl");
  FileRegionHandoffJournalActiveSegmentStore fence_new(rotation_fence_root/"active-111.dwhl");
  check(fence_old.initialize(110,0,fence_lock)==FileRegionHandoffJournalActiveSegmentResult::Durable,
        "initialize old segment for indeterminate rotation fence");
  FileRegionHandoffJournalActiveSegmentAdapter fence_writer(fence_old,110,0,fence_lock);
  RegionHandoffJournal fence_journal;
  check(fence_journal.recover(fence_writer),"recover old segment before indeterminate rotation");
  RegionHandoffJournalRecord first;
  first.transfer_id=11001;first.region={7};first.source={10};first.target={20};first.source_epoch=12;
  check(fence_journal.append(fence_writer,first,&fence_lock),"append before indeterminate rotation");
  CommitThenIndeterminateManifestPublisher uncertain{fence_manifests};
  check(FileRegionHandoffJournalRotation::rotate(fence_journal,fence_writer,fence_new,111,
        fence_checkpoints,fence_sealed,uncertain,fence_lock)==FileRegionHandoffJournalRotationResult::Indeterminate
        &&fence_journal.recovery_required(),"fence journal after lost manifest acknowledgement");
  RegionHandoffJournalRecord rejected;
  rejected.transfer_id=11002;rejected.region={7};rejected.source={10};rejected.target={20};rejected.source_epoch=12;
  check(!fence_journal.append(fence_writer,rejected,&fence_lock),
        "reject stale-writer append after indeterminate manifest commit");
  check(!fence_journal.recover(fence_writer)&&fence_journal.recovery_required(),
        "reject legacy recovery through stale writer while generation outcome is uncertain");
  RegionHandoffJournal restarted;
  check(FileRegionHandoffJournalGenerationRecovery::recover_active(restarted,fence_manifests,
        fence_checkpoints,fence_sealed,fence_new,fence_lock)==RegionHandoffJournalGenerationRecoveryResult::RecoveredActive
        &&restarted.next_sequence()==2&&restarted.latest(11001,{7},{10},{20},12).has_value()
        &&!restarted.latest(11002,{7},{10},{20},12).has_value(),
        "fresh recovery selects committed generation without stale-writer append");
 }
 std::error_code rotation_fence_cleanup_error;
 std::filesystem::remove_all(rotation_fence_root,rotation_fence_cleanup_error);
 check(!rotation_fence_cleanup_error,"remove indeterminate rotation fence test directory");

 // A manifest commit can succeed durably while its acknowledgement is lost.
 // Rotation must report Indeterminate without switching the live writer; a
 // restarted process must nevertheless recover the committed new generation.
 const auto rotation_ambiguous_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-rotation-ambiguous-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCoordinationLock ambiguous_lock(rotation_ambiguous_root/"journal.lock");
  check(ambiguous_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for ambiguous committed rotation");
  FileRegionHandoffJournalCheckpointStore ambiguous_checkpoints(rotation_ambiguous_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore ambiguous_sealed(rotation_ambiguous_root/"sealed");
  FileRegionHandoffJournalManifestStore ambiguous_manifests(rotation_ambiguous_root/"manifests");
  FileRegionHandoffJournalActiveSegmentStore ambiguous_old(rotation_ambiguous_root/"active-100.dwhl");
  FileRegionHandoffJournalActiveSegmentStore ambiguous_new(rotation_ambiguous_root/"active-101.dwhl");
  check(ambiguous_old.initialize(100,0,ambiguous_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "initialize old active file for ambiguous committed rotation");
  FileRegionHandoffJournalActiveSegmentAdapter ambiguous_writer(
   ambiguous_old,100,0,ambiguous_lock);
  RegionHandoffJournal ambiguous_journal;
  check(ambiguous_journal.recover(ambiguous_writer),
        "recover old writer before ambiguous committed rotation");
  RegionHandoffJournalRecord committed_record;
  committed_record.transfer_id=10001;committed_record.region={7};
  committed_record.source={10};committed_record.target={20};
  committed_record.source_epoch=12;
  check(ambiguous_journal.append(ambiguous_writer,committed_record,&ambiguous_lock),
        "append record before ambiguous committed rotation");
  const CommitThenIndeterminateManifestPublisher lost_ack{ambiguous_manifests};
  check(FileRegionHandoffJournalRotation::rotate(
         ambiguous_journal,ambiguous_writer,ambiguous_new,101,
         ambiguous_checkpoints,ambiguous_sealed,lost_ack,ambiguous_lock)==
        FileRegionHandoffJournalRotationResult::Indeterminate,
        "report indeterminate when manifest commit acknowledgement is lost");
  std::vector<RegionHandoffJournalManifest> ambiguous_candidates;
  check(ambiguous_manifests.load_candidates(ambiguous_candidates)&&
        ambiguous_candidates.size()==1&&ambiguous_candidates.front().generation==101,
        "confirm the new manifest generation committed despite lost acknowledgement");
  RegionHandoffJournalLogSegment old_after_ambiguity,new_after_ambiguity;
  check(ambiguous_old.load(100,0,old_after_ambiguity,ambiguous_lock)==
         FileRegionHandoffJournalLoadResult::Loaded&&old_after_ambiguity.records.size()==1&&
        ambiguous_new.load(101,1,new_after_ambiguity,ambiguous_lock)==
         FileRegionHandoffJournalLoadResult::Loaded&&new_after_ambiguity.records.empty(),
        "leave live writer's old segment untouched after ambiguous manifest outcome");
  RegionHandoffJournal recovered_after_ambiguity;
  check(FileRegionHandoffJournalGenerationRecovery::recover_active(
         recovered_after_ambiguity,ambiguous_manifests,ambiguous_checkpoints,
         ambiguous_sealed,ambiguous_new,ambiguous_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        recovered_after_ambiguity.next_sequence()==2&&
        recovered_after_ambiguity.latest(10001,{7},{10},{20},12).has_value(),
        "restart recovery follows durably committed manifest after lost rotation acknowledgement");
  check(FileRegionHandoffJournalRotation::rotate(
         ambiguous_journal,ambiguous_writer,ambiguous_new,101,
         ambiguous_checkpoints,ambiguous_sealed,ambiguous_manifests,ambiguous_lock)==
        FileRegionHandoffJournalRotationResult::AlreadyCurrent,
        "retry same generation reconciles lost commit acknowledgement and switches live writer");
  RegionHandoffJournalRecord after_reconcile;
  after_reconcile.transfer_id=10002;after_reconcile.region={7};
  after_reconcile.source={10};after_reconcile.target={20};
  after_reconcile.source_epoch=12;
  check(ambiguous_journal.append(ambiguous_writer,after_reconcile,&ambiguous_lock),
        "append succeeds after same-generation ambiguous rotation reconciliation");
  RegionHandoffJournal reconciled_restart;
  check(FileRegionHandoffJournalGenerationRecovery::recover_active(
         reconciled_restart,ambiguous_manifests,ambiguous_checkpoints,
         ambiguous_sealed,ambiguous_new,ambiguous_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        reconciled_restart.next_sequence()==3&&
        reconciled_restart.latest(10001,{7},{10},{20},12).has_value()&&
        reconciled_restart.latest(10002,{7},{10},{20},12).has_value(),
        "restart recovery preserves suffix appended after ambiguous rotation reconciliation");
 }
 std::error_code rotation_ambiguous_cleanup_error;
 std::filesystem::remove_all(rotation_ambiguous_root,rotation_ambiguous_cleanup_error);
 check(!rotation_ambiguous_cleanup_error,
       "remove ambiguous committed rotation test directory");

 // A durable manifest commit followed by a failed live-writer rebind must
 // remain recoverable and retryable without advancing to another generation.
 const auto rotation_switch_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-switch-retry-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCheckpointStore switch_checkpoints(rotation_switch_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore switch_sealed(rotation_switch_root/"sealed");
  FileRegionHandoffJournalManifestStore switch_manifests(rotation_switch_root/"manifests");
  FileRegionHandoffJournalActiveSegmentStore switch_old(rotation_switch_root/"active-110.dwhl");
  FileRegionHandoffJournalActiveSegmentStore switch_new(rotation_switch_root/"active-111.dwhl");
  FileRegionHandoffJournalCoordinationLock switch_lock(rotation_switch_root/"journal.lock");
  check(switch_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for committed rotation switch-failure recovery");
  check(switch_old.initialize(110,0,switch_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "initialize old segment for committed switch-failure recovery");
  FileRegionHandoffJournalActiveSegmentAdapter switch_writer(
   switch_old,110,0,switch_lock);
  RegionHandoffJournal switch_journal;
  check(switch_journal.recover(switch_writer),
        "recover old writer before injected post-commit switch failure");
  RegionHandoffJournalRecord first_switch_record;
  first_switch_record.transfer_id=11001;first_switch_record.region={7};
  first_switch_record.source={10};first_switch_record.target={20};
  first_switch_record.source_epoch=12;
  check(switch_journal.append(switch_writer,first_switch_record,&switch_lock),
        "append record before injected post-commit switch failure");
  bool active_file_removed=false;
  const CommitThenRemoveActiveManifestPublisher remove_after_commit{
   switch_manifests,rotation_switch_root/"active-111.dwhl",&active_file_removed};
  check(FileRegionHandoffJournalRotation::rotate(
         switch_journal,switch_writer,switch_new,111,switch_checkpoints,
         switch_sealed,remove_after_commit,switch_lock)==
        FileRegionHandoffJournalRotationResult::CommittedSwitchFailed&&
        active_file_removed,
        "report committed manifest separately when active writer rebind fails");
  std::vector<RegionHandoffJournalManifest> switch_candidates;
  check(switch_manifests.load_candidates(switch_candidates)&&
        switch_candidates.size()==1&&switch_candidates.front().generation==111,
        "keep committed generation authoritative after live switch failure");
  check(switch_new.initialize(111,1,switch_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "recreate prepared active file after injected transient switch failure");
  check(FileRegionHandoffJournalRotation::rotate(
         switch_journal,switch_writer,switch_new,111,switch_checkpoints,
         switch_sealed,switch_manifests,switch_lock)==
        FileRegionHandoffJournalRotationResult::AlreadyCurrent,
        "retry committed generation and rebind live writer after switch failure");
  RegionHandoffJournalRecord second_switch_record;
  second_switch_record.transfer_id=11002;second_switch_record.region={7};
  second_switch_record.source={10};second_switch_record.target={20};
  second_switch_record.source_epoch=12;
  check(switch_journal.append(switch_writer,second_switch_record,&switch_lock),
        "append to active segment after committed switch retry");
  // A retry must not bind to a generation that the active manifest does
  // not name, even if the caller supplies a corresponding active-file path.
  FileRegionHandoffJournalActiveSegmentStore wrong_generation_active(
   rotation_switch_root/"active-112.dwhl");
  switch_journal.require_recovery();
  check(FileRegionHandoffJournalRotation::rotate(
         switch_journal,switch_writer,wrong_generation_active,112,
         switch_checkpoints,switch_sealed,switch_manifests,switch_lock)==
        FileRegionHandoffJournalRotationResult::Indeterminate&&
        switch_journal.recovery_required(),
        "reject retry when active manifest names a different generation");
  RegionHandoffJournalRecord rejected_wrong_generation_record;
  rejected_wrong_generation_record.transfer_id=11003;
  rejected_wrong_generation_record.region={7};
  rejected_wrong_generation_record.source={10};
  rejected_wrong_generation_record.target={20};
  rejected_wrong_generation_record.source_epoch=12;
  check(!switch_journal.append(switch_writer,rejected_wrong_generation_record,&switch_lock),
        "keep journal fenced after rejecting wrong-generation retry");
  // A publisher-only decorator cannot authenticate the durable active
  // // generation. Retry must fail closed instead of trusting its publish API.
  const PublisherOnlyManifestPublisher publisher_only;
  check(FileRegionHandoffJournalRotation::rotate(
         switch_journal,switch_writer,switch_new,111,
         switch_checkpoints,switch_sealed,publisher_only,switch_lock)==
        FileRegionHandoffJournalRotationResult::Indeterminate&&
        switch_journal.recovery_required(),
        "keep journal fenced when retry publisher cannot expose readable manifests");
  // Drop the original process lock and construct fresh store objects before
  // recovery, so the test does not rely on the pre-crash writer's in-memory state.
  switch_lock.unlock();
  FileRegionHandoffJournalCoordinationLock restarted_lock(
   rotation_switch_root/"journal.lock");
  check(restarted_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "reacquire journal lock from a fresh process context");
  FileRegionHandoffJournalCheckpointStore restarted_checkpoints(
   rotation_switch_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore restarted_sealed(
   rotation_switch_root/"sealed");
  FileRegionHandoffJournalManifestStore restarted_manifests(
   rotation_switch_root/"manifests");
  FileRegionHandoffJournalActiveSegmentStore restarted_active(
   rotation_switch_root/"active-111.dwhl");
  RegionHandoffJournal switch_restart;
  check(FileRegionHandoffJournalGenerationRecovery::recover_active(
         switch_restart,restarted_manifests,restarted_checkpoints,restarted_sealed,
         restarted_active,restarted_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        switch_restart.next_sequence()==3&&
        switch_restart.latest(11001,{7},{10},{20},12).has_value()&&
        switch_restart.latest(11002,{7},{10},{20},12).has_value(),
        "fresh-process recovery retains checkpoint history and suffix after switch retry");
 }
 std::error_code rotation_switch_cleanup_error;
 std::filesystem::remove_all(rotation_switch_root,rotation_switch_cleanup_error);
 check(!rotation_switch_cleanup_error,
       "remove committed rotation switch-failure test directory");

 // Recovery of a committed rotation must replay the mutable active suffix,
 // not just the immutable empty segment that records the checkpoint boundary.
 const auto active_recovery_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-active-recovery-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCheckpointStore active_cps(active_recovery_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore active_sealed(active_recovery_root/"sealed");
  FileRegionHandoffJournalManifestStore active_manifests(active_recovery_root/"manifests");
  FileRegionHandoffJournalActiveSegmentStore active_live(
   active_recovery_root/"active-52.dwhl");
  FileRegionHandoffJournalCoordinationLock active_recovery_lock(
   active_recovery_root/"journal.lock");
  check(active_recovery_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for active-segment generation recovery");
  RegionHandoffJournalCheckpoint active_checkpoint{52,0,{}};
  RegionHandoffJournalLogSegment sealed_boundary{52,0,{}};
  check(active_live.initialize(52,0,active_recovery_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "initialize mutable segment before publishing its manifest");
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         active_checkpoint,sealed_boundary,1,active_cps,active_sealed,
         active_manifests,active_recovery_lock)==
        RegionHandoffJournalGenerationPublishResult::Durable,
        "commit checkpoint and empty immutable rotation boundary");
  FileRegionHandoffJournalActiveSegmentAdapter active_writer(
   active_live,52,0,active_recovery_lock);
  RegionHandoffJournal live_journal;
  check(live_journal.recover_from_checkpoint(active_checkpoint,active_writer),
        "open the newly committed active generation");
  RegionHandoffJournalRecord active_record;
  active_record.transfer_id=5201;active_record.region={7};active_record.source={10};
  active_record.target={20};active_record.source_epoch=12;
  check(live_journal.append(active_writer,active_record,&active_recovery_lock),
        "append a post-commit record to the mutable active suffix");
  RegionHandoffJournal recovered_active_journal;
  std::atomic<bool> recovery_started{false};
  std::atomic<bool> recovery_finished{false};
  auto recovery_result=RegionHandoffJournalGenerationRecoveryResult::Indeterminate;
  auto held_recovery_transaction=active_recovery_lock.acquire_local_transaction();
  std::thread recovery_worker([&] {
   recovery_started.store(true,std::memory_order_release);
   recovery_result=FileRegionHandoffJournalGenerationRecovery::recover_active(
    recovered_active_journal,active_manifests,active_cps,active_sealed,
    active_live,active_recovery_lock);
   recovery_finished.store(true,std::memory_order_release);
  });
  while(!recovery_started.load(std::memory_order_acquire))std::this_thread::yield();
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  const bool recovery_waited=!recovery_finished.load(std::memory_order_acquire);
  held_recovery_transaction.unlock();
  recovery_worker.join();
  check(recovery_waited,"generation recovery waits for an in-flight local journal transaction");
  check(recovery_result==RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        recovered_active_journal.next_sequence()==2&&
        recovered_active_journal.latest(5201,{7},{10},{20},12).has_value(),
        "recover the post-checkpoint mutable suffix after restart");

  // If the active manifest cannot resolve its mutable file, recovery must
  // select the previous manifest's generation-specific active file.
  FileRegionHandoffJournalActiveSegmentStore next_live(
   active_recovery_root/"active-53.dwhl");
  check(next_live.initialize(53,0,active_recovery_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "initialize next generation active segment before manifest publication");
  RegionHandoffJournalCheckpoint next_checkpoint{53,0,{}};
  RegionHandoffJournalLogSegment next_boundary{53,0,{}};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         next_checkpoint,next_boundary,2,active_cps,active_sealed,
         active_manifests,active_recovery_lock)==
        RegionHandoffJournalGenerationPublishResult::Durable,
        "publish next generation while retaining previous manifest");
  // A present but malformed mutable active file is a verifiably corrupt
  // candidate, so recovery may use the retained previous generation.
  {
   std::ofstream corrupt_active(active_recovery_root/"active-53.dwhl",
                                std::ios::binary|std::ios::trunc);
   const char damage[]={'D','W','H','L'};
   corrupt_active.write(damage,sizeof(damage));
   check(static_cast<bool>(corrupt_active),
         "write malformed active segment before previous-generation fallback");
  }
  RegionHandoffJournal corrupt_active_fallback;
  check(FileRegionHandoffJournalGenerationRecovery::recover_active(
         corrupt_active_fallback,active_manifests,active_cps,active_sealed,
         [&next_live,&active_live](std::uint64_t generation)
          ->const FileRegionHandoffJournalActiveSegmentStore* {
          if(generation==53)return &next_live;
          if(generation==52)return &active_live;
          return nullptr;
         },active_recovery_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious&&
        corrupt_active_fallback.next_sequence()==2&&
        corrupt_active_fallback.latest(5201,{7},{10},{20},12).has_value(),
        "fall back to the valid previous active segment when the current segment is corrupt");

  RegionHandoffJournal previous_generation_journal;
  check(FileRegionHandoffJournalGenerationRecovery::recover_active(
         previous_generation_journal,active_manifests,active_cps,active_sealed,
         [&active_live](std::uint64_t generation)
          ->const FileRegionHandoffJournalActiveSegmentStore* {
          return generation==52?&active_live:nullptr;
         },active_recovery_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious&&
        previous_generation_journal.next_sequence()==2&&
        previous_generation_journal.latest(5201,{7},{10},{20},12).has_value(),
        "fall back to the previous manifest's own mutable active segment");

  // A mutable active file that resolves through a symlink/reparse point is
  // ambiguous I/O, not a missing/corrupt candidate; recovery must not fallback.
  {
   const auto active_path=active_recovery_root/"active-53.dwhl";
   const auto saved_path=active_recovery_root/"active-53.saved";
   std::error_code stage_error;
   std::filesystem::rename(active_path,saved_path,stage_error);
   check(!stage_error,"stage malformed active file before mutable-segment I/O test");
   if(!stage_error){
#ifdef _WIN32
    const bool link_created=CreateSymbolicLinkW(
     active_path.c_str(),(active_recovery_root/"active-52.dwhl").c_str(),
     SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)!=0;
#else
    std::error_code link_error;
    std::filesystem::create_symlink(active_recovery_root/"active-52.dwhl",
                                    active_path,link_error);
    const bool link_created=!link_error;
#endif
    if(link_created){
     RegionHandoffJournal active_io_failure;
     const auto result=FileRegionHandoffJournalGenerationRecovery::recover_active(
      active_io_failure,active_manifests,active_cps,active_sealed,
      [&next_live,&active_live](std::uint64_t generation)
       ->const FileRegionHandoffJournalActiveSegmentStore* {
       if(generation==53)return &next_live;
       if(generation==52)return &active_live;
       return nullptr;
      },active_recovery_lock);
     check(result==RegionHandoffJournalGenerationRecoveryResult::Indeterminate,
           "mutable active-segment reparse I/O error prevents previous-generation fallback");
     std::error_code remove_link_error;
     std::filesystem::remove(active_path,remove_link_error);
     check(!remove_link_error,"remove mutable active-segment I/O test link");
    }
    std::error_code restore_error;
    std::filesystem::rename(saved_path,active_path,restore_error);
    check(!restore_error,"restore active file after mutable-segment I/O test");
   }
  }

  // A resolver can find the active generation's store even though the
  // generation-bound file itself has disappeared. Missing is recoverable
  // corruption and must fall back to the retained previous generation.
  std::error_code remove_missing_active_error;
  std::filesystem::remove(active_recovery_root/"active-53.dwhl",
                          remove_missing_active_error);
  check(!remove_missing_active_error,
        "remove active generation file before missing-file fallback fixture");
  FileRegionHandoffJournalActiveSegmentStore missing_active(
   active_recovery_root/"active-53.dwhl");
  RegionHandoffJournal missing_active_fallback;
  check(FileRegionHandoffJournalGenerationRecovery::recover_active(
         missing_active_fallback,active_manifests,active_cps,active_sealed,
         [&missing_active,&active_live](std::uint64_t generation)
          ->const FileRegionHandoffJournalActiveSegmentStore* {
          if(generation==53)return &missing_active;
          if(generation==52)return &active_live;
          return nullptr;
         },active_recovery_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious&&
        missing_active_fallback.next_sequence()==2&&
        missing_active_fallback.latest(5201,{7},{10},{20},12).has_value(),
        "fall back when the active manifest's mutable file is missing");
 }
 std::error_code active_recovery_cleanup_error;
 std::filesystem::remove_all(active_recovery_root,active_recovery_cleanup_error);
 check(!active_recovery_cleanup_error,"remove active generation recovery directory");

 // The append-only journal must reject a symlink/reparse point on both read and write.
 const auto journal_link_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-journal-link-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto journal_target=journal_link_root/"target.log";
 const auto journal_link=journal_link_root/"linked.log";
 std::filesystem::create_directories(journal_link_root);
 { std::ofstream output(journal_target,std::ios::binary); output<<"do not modify"; }
#ifdef _WIN32
 const bool journal_link_created=CreateSymbolicLinkW(journal_link.c_str(),journal_target.c_str(),
  SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)!=0;
#else
 std::error_code journal_link_error;
 std::filesystem::create_symlink(journal_target,journal_link,journal_link_error);
 const bool journal_link_created=!journal_link_error;
#endif
 check(journal_link_created,"create journal symlink fixture");
 if(journal_link_created) {
  FileRegionHandoffJournalStore linked_store(journal_link);
  FileRegionHandoffJournalCoordinationLock linked_lock(journal_link_root/"journal.lock");
  check(linked_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,"acquire linked journal coordination lock");
  RegionHandoffJournalRecord linked_record;
  linked_record.sequence=1;linked_record.transfer_id=9002;linked_record.region={7};linked_record.source={10};
  linked_record.target={20};linked_record.source_epoch=12;
  const auto linked_bytes=RegionHandoffJournalCodec::encode(linked_record);
  check(linked_bytes&&linked_store.append_and_flush(*linked_bytes,&linked_lock)==RegionHandoffJournalAppendResult::NotWritten,
        "reject append through journal symlink");
  std::vector<std::vector<std::uint8_t>> linked_records;
  check(!linked_store.read_all(linked_records),"reject read through journal symlink");
 }
 // The configured byte limit is enforced before a record can be partially appended.
 // An exactly-full journal remains readable, while the next complete record is rejected.
 const auto bounded_journal_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-journal-capacity-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  constexpr auto one_record_limit=region_handoff_journal_detail::encoded_bytes;
  FileRegionHandoffJournalStore first_bounded_store(bounded_journal_root/"journal.log",one_record_limit);
  FileRegionHandoffJournalCoordinationLock bounded_lock(bounded_journal_root/"journal.lock");
  check(bounded_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for bounded journal capacity regression");
  RegionHandoffJournalRecord first_bounded_record;
  first_bounded_record.sequence=1;first_bounded_record.transfer_id=9005;
  first_bounded_record.region={7};first_bounded_record.source={10};
  first_bounded_record.target={20};first_bounded_record.source_epoch=12;
  const auto first_bounded_bytes=RegionHandoffJournalCodec::encode(first_bounded_record);
  check(first_bounded_bytes&&first_bounded_store.append_and_flush(*first_bounded_bytes,&bounded_lock)==
        RegionHandoffJournalAppendResult::Durable,
        "allow a record that exactly fills the configured journal capacity");
  auto second_bounded_record=first_bounded_record;
  second_bounded_record.sequence=2;second_bounded_record.transfer_id=9006;
  const auto second_bounded_bytes=RegionHandoffJournalCodec::encode(second_bounded_record);
  FileRegionHandoffJournalStore second_bounded_store(bounded_journal_root/"journal.log",one_record_limit);
  check(second_bounded_bytes&&second_bounded_store.append_and_flush(*second_bounded_bytes,&bounded_lock)==
        RegionHandoffJournalAppendResult::NotWritten,
        "enforce journal capacity across independent store instances without writing bytes");
  std::vector<std::vector<std::uint8_t>> bounded_records;
  check(first_bounded_store.read_all(bounded_records)&&bounded_records.size()==1&&
        first_bounded_bytes&&bounded_records.front()==*first_bounded_bytes,
        "preserve the complete readable journal after capacity rejection");
 }
 // Reopening an existing journal with a stricter capacity must fail closed
 // when the durable file is already larger than the new store's configured limit.
 const auto oversized_journal_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-journal-oversized-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  constexpr auto one_record_limit=region_handoff_journal_detail::encoded_bytes;
  FileRegionHandoffJournalStore seeded_store(oversized_journal_root/"journal.log",one_record_limit*2);
  FileRegionHandoffJournalCoordinationLock oversized_lock(oversized_journal_root/"journal.lock");
  check(oversized_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for pre-existing oversized journal regression");
  RegionHandoffJournalRecord seeded_record;
  seeded_record.sequence=1;seeded_record.transfer_id=9007;seeded_record.region={7};
  seeded_record.source={10};seeded_record.target={20};seeded_record.source_epoch=12;
  const auto seeded_bytes=RegionHandoffJournalCodec::encode(seeded_record);
  check(seeded_bytes&&seeded_store.append_and_flush(*seeded_bytes,&oversized_lock)==
        RegionHandoffJournalAppendResult::Durable,
        "write first record before reopening journal with smaller capacity");
  seeded_record.sequence=2;seeded_record.transfer_id=9008;
  const auto second_seeded_bytes=RegionHandoffJournalCodec::encode(seeded_record);
  check(second_seeded_bytes&&seeded_store.append_and_flush(*second_seeded_bytes,&oversized_lock)==
        RegionHandoffJournalAppendResult::Durable,
        "write second record before reopening journal with smaller capacity");
  FileRegionHandoffJournalStore restricted_store(oversized_journal_root/"journal.log",one_record_limit);
  std::vector<std::vector<std::uint8_t>> restricted_records;
  check(!restricted_store.read_all(restricted_records)&&restricted_records.empty(),
        "reject reading a pre-existing journal larger than configured capacity");
  seeded_record.sequence=3;seeded_record.transfer_id=9009;
  const auto third_seeded_bytes=RegionHandoffJournalCodec::encode(seeded_record);
  check(third_seeded_bytes&&restricted_store.append_and_flush(*third_seeded_bytes,&oversized_lock)==
        RegionHandoffJournalAppendResult::NotWritten,
        "reject append to a pre-existing journal larger than configured capacity");
  std::vector<std::vector<std::uint8_t>> preserved_records;
  check(seeded_store.read_all(preserved_records)&&preserved_records.size()==2,
        "preserve pre-existing oversized journal records without mutation");
 }
 std::error_code oversized_journal_cleanup_error;
 std::filesystem::remove_all(oversized_journal_root,oversized_journal_cleanup_error);
 check(!oversized_journal_cleanup_error,"remove oversized journal capacity fixture");
 std::error_code bounded_journal_cleanup_error;
 std::filesystem::remove_all(bounded_journal_root,bounded_journal_cleanup_error);
 check(!bounded_journal_cleanup_error,"remove bounded journal capacity fixture");

#ifndef _WIN32
 // A journal pins its parent directory at construction. Replacing the path
 // afterwards must not redirect reads or appends into the replacement.
 const auto pinned_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-pinned-parent-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto pinned_dir=pinned_root/"journal-dir";
 const auto moved_dir=pinned_root/"journal-dir-moved";
 std::filesystem::create_directories(pinned_dir);
 {
  FileRegionHandoffJournalStore pinned_store(pinned_dir/"journal.log");
  std::filesystem::rename(pinned_dir,moved_dir);
  std::filesystem::create_directories(pinned_dir);
  FileRegionHandoffJournalCoordinationLock pinned_lock(pinned_root/"journal.lock");
  check(pinned_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for pinned journal parent regression");
  RegionHandoffJournalRecord pinned_record;
  pinned_record.sequence=1;pinned_record.transfer_id=9004;pinned_record.region={7};
  pinned_record.source={10};pinned_record.target={20};pinned_record.source_epoch=12;
  const auto pinned_bytes=RegionHandoffJournalCodec::encode(pinned_record);
  check(pinned_bytes.has_value(),"encode pinned journal parent fixture record");
  if(pinned_bytes) {
   check(pinned_store.append_and_flush(*pinned_bytes,&pinned_lock)==
             RegionHandoffJournalAppendResult::Durable,
         "append remains bound to pinned journal parent after path replacement");
  }
  std::vector<std::vector<std::uint8_t>> pinned_records;
  check(pinned_store.read_all(pinned_records)&&pinned_records.size()==1,
        "read remains bound to pinned journal parent after path replacement");
 }
 check(std::filesystem::exists(moved_dir/"journal.log"),
       "pinned journal writes into renamed original directory");
 check(!std::filesystem::exists(pinned_dir/"journal.log"),
       "pinned journal does not write into replacement directory");
 std::error_code pinned_cleanup_error;
 std::filesystem::remove_all(pinned_root,pinned_cleanup_error);
 check(!pinned_cleanup_error,"remove pinned journal parent fixture");
#endif
#ifndef _WIN32
 // An unlinked pinned parent cannot safely accept writes or appear as an empty journal.
 const auto unlinked_journal_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-unlinked-journal-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto unlinked_journal_dir=unlinked_journal_root/"store";
 std::filesystem::create_directories(unlinked_journal_dir);
 {
  FileRegionHandoffJournalStore unlinked_store(unlinked_journal_dir/"journal.log");
  FileRegionHandoffJournalCoordinationLock unlinked_lock(unlinked_journal_root/"journal.lock");
  check(unlinked_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire coordination lock for unlinked journal parent regression");
  std::error_code remove_parent_error;
  std::filesystem::remove(unlinked_journal_dir,remove_parent_error);
  check(!remove_parent_error,"unlink empty pinned journal parent fixture");
  RegionHandoffJournalRecord unlinked_record;
  unlinked_record.sequence=1;unlinked_record.transfer_id=9005;unlinked_record.region={7};
  unlinked_record.source={10};unlinked_record.target={20};unlinked_record.source_epoch=12;
  const auto unlinked_bytes=RegionHandoffJournalCodec::encode(unlinked_record);
  check(unlinked_bytes.has_value(),"encode unlinked journal parent fixture record");
  if(unlinked_bytes)
   check(unlinked_store.append_and_flush(*unlinked_bytes,&unlinked_lock)==RegionHandoffJournalAppendResult::NotWritten,
         "refuse append into unlinked journal parent");
  std::vector<std::vector<std::uint8_t>> unlinked_records;
  check(!unlinked_store.read_all(unlinked_records),
        "refuse journal read from unlinked parent instead of reporting empty history");
 }
 std::error_code unlinked_journal_cleanup_error;
 std::filesystem::remove_all(unlinked_journal_root,unlinked_journal_cleanup_error);
 check(!unlinked_journal_cleanup_error,"remove unlinked journal parent fixture");
#endif
#ifndef _WIN32
 // The lock file is opened relative to its pinned parent directory. Renaming
 // that parent after construction must not redirect the lock to a replacement.
 const auto pinned_lock_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-pinned-lock-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto moved_lock_root=std::filesystem::path(pinned_lock_root.string()+"-moved");
 {
  FileRegionHandoffJournalCoordinationLock pinned_directory_lock(pinned_lock_root/"journal.lock");
  std::filesystem::rename(pinned_lock_root,moved_lock_root);
  std::filesystem::create_directories(pinned_lock_root);
  check(pinned_directory_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock through pinned parent after path replacement");
  FileRegionHandoffJournalCoordinationLock replacement_directory_lock(pinned_lock_root/"journal.lock");
  check(replacement_directory_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "replacement path has an independent coordination lock");
  check(std::filesystem::exists(moved_lock_root/"journal.lock")&&
        std::filesystem::exists(pinned_lock_root/"journal.lock"),
        "pinned and replacement lock paths are distinct");
 }
 std::error_code pinned_lock_cleanup_error;
 std::filesystem::remove_all(moved_lock_root,pinned_lock_cleanup_error);
 check(!pinned_lock_cleanup_error,"remove renamed pinned lock directory");
 std::filesystem::remove_all(pinned_lock_root,pinned_lock_cleanup_error);
 check(!pinned_lock_cleanup_error,"remove replacement pinned lock directory");

 // An open lock descriptor must not claim coordination after its parent is unlinked.
 const auto unlinked_lock_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-unlinked-lock-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  const auto unlinked_lock_path=unlinked_lock_root/"journal.lock";
  FileRegionHandoffJournalCoordinationLock unlinked_parent_lock(unlinked_lock_path);
  check(unlinked_parent_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire coordination lock before unlinking its parent");
  std::error_code remove_lock_file_error;
  std::filesystem::remove(unlinked_lock_path,remove_lock_file_error);
  check(!remove_lock_file_error,"unlink open coordination lock file fixture");
  std::error_code remove_lock_parent_error;
  std::filesystem::remove(unlinked_lock_root,remove_lock_parent_error);
  check(!remove_lock_parent_error,"unlink pinned coordination lock parent fixture");
  check(!unlinked_parent_lock.owns_lock(),
        "unlinked coordination lock parent is not reported as owned");
  check(unlinked_parent_lock.try_lock_result()==FileRegionHandoffJournalLockResult::IoError,
        "refuse try-lock through unlinked coordination lock parent");
  check(unlinked_parent_lock.lock()==FileRegionHandoffJournalLockResult::IoError,
        "refuse blocking lock through unlinked coordination lock parent");
 }
#endif
 // The coordination lock itself must never follow a symlink/reparse point.
 const auto lock_target=journal_link_root/"lock-target";
 const auto lock_link=journal_link_root/"lock-linked";
 { std::ofstream output(lock_target,std::ios::binary); output<<"lock target"; }
#ifdef _WIN32
 const bool lock_link_created=CreateSymbolicLinkW(lock_link.c_str(),lock_target.c_str(),
  SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)!=0;
#else
 std::error_code lock_link_error;
 std::filesystem::create_symlink(lock_target,lock_link,lock_link_error);
 const bool lock_link_created=!lock_link_error;
#endif
 check(lock_link_created,"create coordination lock symlink fixture");
 if(lock_link_created) {
  bool rejected=false;
  try { FileRegionHandoffJournalCoordinationLock unsafe_lock(lock_link); }
  catch(const std::exception&) { rejected=true; }
  check(rejected,"reject coordination lock symlink/reparse point");
 }
 std::error_code journal_link_cleanup_error;
 std::filesystem::remove_all(journal_link_root,journal_link_cleanup_error);
 check(!journal_link_cleanup_error,"remove journal symlink fixture");
#ifndef _WIN32
 // Reject non-regular filesystem objects without opening/blocking on a FIFO.
 const auto fifo_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-fifo-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto fifo_checkpoint_dir=fifo_root/"checkpoints";
 const auto fifo_segment_dir=fifo_root/"segments";
 const auto fifo_manifest_dir=fifo_root/"manifests";
 const auto fifo_journal_path=fifo_root/"journal.log";
 {
  FileRegionHandoffJournalStore fifo_journal(fifo_journal_path);
  FileRegionHandoffJournalCoordinationLock fifo_journal_lock(fifo_root/"journal.lock");
  FileRegionHandoffJournalCheckpointStore fifo_checkpoints(fifo_checkpoint_dir);
  FileRegionHandoffJournalLogSegmentStore fifo_segments(fifo_segment_dir);
  FileRegionHandoffJournalManifestStore fifo_manifests(fifo_manifest_dir);
  RegionHandoffJournalCheckpoint checkpoint_out;
  RegionHandoffJournalLogSegment segment_out;
  std::vector<RegionHandoffJournalManifest> manifest_out;
  const auto checkpoint_fifo=fifo_checkpoint_dir/"checkpoint-77.dwhc";
  const auto segment_fifo=fifo_segment_dir/"log-segment-77.dwhl";
  const auto manifest_fifo=fifo_manifest_dir/"manifest.active.dwhm";
  check(::mkfifo(checkpoint_fifo.c_str(),0600)==0,"create checkpoint FIFO fixture");
  check(::mkfifo(segment_fifo.c_str(),0600)==0,"create segment FIFO fixture");
  check(::mkfifo(manifest_fifo.c_str(),0600)==0,"create manifest FIFO fixture");
  check(::mkfifo(fifo_journal_path.c_str(),0600)==0,"create append-only journal FIFO fixture");
  const auto fifo_lock_path=fifo_root/"coordination-lock-fifo";
  check(::mkfifo(fifo_lock_path.c_str(),0600)==0,"create coordination lock FIFO fixture");
  bool fifo_lock_rejected=false;
  try { FileRegionHandoffJournalCoordinationLock invalid_fifo_lock(fifo_lock_path); }
  catch(const std::exception&) { fifo_lock_rejected=true; }
  check(fifo_lock_rejected,"reject coordination lock FIFO without blocking");
  check(fifo_journal_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire coordination lock for FIFO journal rejection");
  RegionHandoffJournalRecord fifo_record;
  fifo_record.sequence=1;fifo_record.transfer_id=9003;fifo_record.region={7};
  fifo_record.source={10};fifo_record.target={20};fifo_record.source_epoch=12;
  const auto fifo_record_bytes=RegionHandoffJournalCodec::encode(fifo_record);
  check(fifo_record_bytes.has_value(),"encode append-only journal FIFO fixture record");
  if(fifo_record_bytes) {
   check(fifo_journal.append_and_flush(*fifo_record_bytes,&fifo_journal_lock)==
             RegionHandoffJournalAppendResult::NotWritten,
         "reject append-only journal FIFO without blocking");
  }
  std::vector<std::vector<std::uint8_t>> fifo_journal_records;
  check(!fifo_journal.read_all(fifo_journal_records),
        "reject append-only journal FIFO read without blocking");
  check(fifo_checkpoints.load_result(77,checkpoint_out)==FileRegionHandoffJournalLoadResult::IoError,
        "reject checkpoint FIFO without blocking");
  check(fifo_segments.load_result(77,0,0,segment_out)==FileRegionHandoffJournalLoadResult::IoError,
        "reject log segment FIFO without blocking");
  check(fifo_manifests.load_candidates_result(manifest_out)==FileRegionHandoffJournalLoadResult::IoError,
        "reject manifest FIFO without blocking");
  const RegionHandoffJournalCheckpoint fifo_checkpoint{77,0,{}};
  const RegionHandoffJournalLogSegment fifo_segment{77,0,{}};
  const RegionHandoffJournalManifest fifo_manifest{77,77,77,0,0,0};
  check(fifo_checkpoints.publish(fifo_checkpoint,fifo_journal_lock)==
            RegionHandoffJournalCheckpointStoreResult::Indeterminate,
        "refuse checkpoint publication over FIFO without blocking");
  check(fifo_segments.publish(fifo_segment,fifo_journal_lock)==
            RegionHandoffJournalLogSegmentStoreResult::Indeterminate,
        "refuse log segment publication over FIFO without blocking");
  check(fifo_manifests.publish(fifo_manifest,fifo_journal_lock)==
            RegionHandoffJournalManifestStoreResult::Indeterminate,
        "refuse manifest publication over FIFO without blocking");
 }
 std::error_code fifo_cleanup_error;
 std::filesystem::remove_all(fifo_root,fifo_cleanup_error);
 check(!fifo_cleanup_error,"remove FIFO rejection test directory");

 // Checkpoint and segment readers must reject POSIX symlinks without
 // following them, matching the Windows reparse-point contract.
 const auto store_link_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-store-links-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto store_link_checkpoint_dir=store_link_root/"checkpoints";
 const auto store_link_segment_dir=store_link_root/"segments";
 std::filesystem::create_directories(store_link_checkpoint_dir);
 std::filesystem::create_directories(store_link_segment_dir);
 const auto store_link_target=store_link_root/"regular-target.bin";
 { std::ofstream output(store_link_target,std::ios::binary); output<<"regular target"; }
 const auto store_checkpoint_link=store_link_checkpoint_dir/"checkpoint-77.dwhc";
 const auto store_segment_link=store_link_segment_dir/"log-segment-77.dwhl";
 std::error_code store_checkpoint_link_error,store_segment_link_error;
 std::filesystem::create_symlink(store_link_target,store_checkpoint_link,store_checkpoint_link_error);
 std::filesystem::create_symlink(store_link_target,store_segment_link,store_segment_link_error);
 check(!store_checkpoint_link_error,"create checkpoint store symlink fixture");
 check(!store_segment_link_error,"create segment store symlink fixture");

 if(!store_checkpoint_link_error&&!store_segment_link_error) {
  FileRegionHandoffJournalCheckpointStore publish_linked_checkpoints(store_link_checkpoint_dir);
  FileRegionHandoffJournalLogSegmentStore publish_linked_segments(store_link_segment_dir);
  FileRegionHandoffJournalCoordinationLock publish_link_lock(store_link_root/"journal.lock");
  check(publish_link_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for checkpoint and segment symlink publication rejection");
  const RegionHandoffJournalCheckpoint symlink_checkpoint{77,0,{}};
  const RegionHandoffJournalLogSegment symlink_segment{77,0,{}};
  check(publish_linked_checkpoints.publish(symlink_checkpoint,publish_link_lock)==
            RegionHandoffJournalCheckpointStoreResult::Indeterminate,
        "refuse checkpoint publication over a symlink generation path");
  check(publish_linked_segments.publish(symlink_segment,publish_link_lock)==
            RegionHandoffJournalLogSegmentStoreResult::Indeterminate,
        "refuse log segment publication over a symlink generation path");
  std::ifstream target_input(store_link_target,std::ios::binary);
  const std::string target_contents((std::istreambuf_iterator<char>(target_input)),
                                    std::istreambuf_iterator<char>());
  check(target_contents=="regular target",
        "preserve symlink target bytes after rejected checkpoint and segment publication");
 }
 if(!store_checkpoint_link_error&&!store_segment_link_error) {
  FileRegionHandoffJournalCheckpointStore linked_checkpoints(store_link_checkpoint_dir);
  FileRegionHandoffJournalLogSegmentStore linked_segments(store_link_segment_dir);
  RegionHandoffJournalCheckpoint linked_checkpoint_out;
  RegionHandoffJournalLogSegment linked_segment_out;
  check(linked_checkpoints.load_result(77,linked_checkpoint_out)==FileRegionHandoffJournalLoadResult::IoError,
        "reject checkpoint store symlink without following target");
  check(linked_segments.load_result(77,0,0,linked_segment_out)==FileRegionHandoffJournalLoadResult::IoError,
        "reject log segment store symlink without following target");
 }
#ifndef _WIN32
 // Store constructors must not accept a final directory component that is a symlink.
 const auto directory_link_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-directory-links-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto directory_link_target=directory_link_root/"real-store";
 const auto directory_link_path=directory_link_root/"store-link";
 std::filesystem::create_directories(directory_link_target);
 std::error_code directory_link_error;
 std::filesystem::create_directory_symlink(directory_link_target,directory_link_path,directory_link_error);
 check(!directory_link_error,"create store directory symlink fixture");
 if(!directory_link_error) {
  bool snapshot_rejected=false,checkpoint_rejected=false,segment_rejected=false,manifest_rejected=false;
  try { FileRegionStateSnapshotStore store(directory_link_path); } catch(const std::exception&) { snapshot_rejected=true; }
  try { FileRegionHandoffJournalCheckpointStore store(directory_link_path); } catch(const std::exception&) { checkpoint_rejected=true; }
  try { FileRegionHandoffJournalLogSegmentStore store(directory_link_path); } catch(const std::exception&) { segment_rejected=true; }
  try { FileRegionHandoffJournalManifestStore store(directory_link_path); } catch(const std::exception&) { manifest_rejected=true; }
  check(snapshot_rejected,"reject snapshot store directory symlink");
  check(checkpoint_rejected,"reject checkpoint store directory symlink");
  check(segment_rejected,"reject log segment store directory symlink");
  check(manifest_rejected,"reject manifest store directory symlink");
 }
 std::error_code directory_link_cleanup_error;
 std::filesystem::remove_all(directory_link_root,directory_link_cleanup_error);
 check(!directory_link_cleanup_error,"remove store directory symlink fixture");

 // Every file-backed store must reject a pre-existing symlink in an ancestor component.
 const auto ancestor_link_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-store-ancestor-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto ancestor_target=ancestor_link_root/"real-parent";
 const auto ancestor_link=ancestor_link_root/"parent-link";
 std::filesystem::create_directories(ancestor_target);
 std::error_code ancestor_link_error;
 std::filesystem::create_directory_symlink(ancestor_target,ancestor_link,ancestor_link_error);
 check(!ancestor_link_error,"create storage ancestor symlink fixture");
 if(!ancestor_link_error) {
  bool snapshot_rejected=false,checkpoint_rejected=false,segment_rejected=false,manifest_rejected=false;
  bool journal_rejected=false,coordination_lock_rejected=false;
  try { FileRegionStateSnapshotStore store(ancestor_link/"snapshots"); }
  catch(const std::exception&) { snapshot_rejected=true; }
  try { FileRegionHandoffJournalCheckpointStore store(ancestor_link/"checkpoints"); }
  catch(const std::exception&) { checkpoint_rejected=true; }
  try { FileRegionHandoffJournalLogSegmentStore store(ancestor_link/"segments"); }
  catch(const std::exception&) { segment_rejected=true; }
  try { FileRegionHandoffJournalManifestStore store(ancestor_link/"manifests"); }
  catch(const std::exception&) { manifest_rejected=true; }
  try { FileRegionHandoffJournalStore store(ancestor_link/"journal.log"); }
  catch(const std::exception&) { journal_rejected=true; }
  try { FileRegionHandoffJournalCoordinationLock store(ancestor_link/"journal.lock"); }
  catch(const std::exception&) { coordination_lock_rejected=true; }
  check(snapshot_rejected,"reject snapshot store ancestor symlink");
  bool traversal_rejected=false;
  try { FileRegionStateSnapshotStore store(ancestor_link/".."/"snapshots"); }
  catch(const std::exception&) { traversal_rejected=true; }
  check(traversal_rejected,"reject symlink before parent traversal in store path");
  const int traversal_directory_fd =
      file_store_path_detail::open_directory_without_symlinks(ancestor_link/".."/"real-parent");
  const bool traversal_handle_rejected = traversal_directory_fd < 0;
  if (traversal_directory_fd >= 0) ::close(traversal_directory_fd);
  check(traversal_handle_rejected,
        "reject symlink before parent traversal in no-follow directory walker");
  // Ordinary parent traversal remains valid when every traversed component is a real directory.
  const auto ordinary_parent_child = ancestor_target/"child";
  std::filesystem::create_directories(ordinary_parent_child);
  const int ordinary_parent_fd =
      file_store_path_detail::open_directory_without_symlinks(ordinary_parent_child/"..");
  struct stat expected_parent_info{}, opened_parent_info{};
  const bool ordinary_parent_accepted =
      ordinary_parent_fd >= 0 &&
      ::stat(ancestor_target.c_str(), &expected_parent_info) == 0 &&
      ::fstat(ordinary_parent_fd, &opened_parent_info) == 0 &&
      expected_parent_info.st_dev == opened_parent_info.st_dev &&
      expected_parent_info.st_ino == opened_parent_info.st_ino;
  if (ordinary_parent_fd >= 0) ::close(ordinary_parent_fd);
  check(ordinary_parent_accepted,
        "allow ordinary parent traversal in no-follow directory walker");
  check(checkpoint_rejected,"reject checkpoint store ancestor symlink");
  check(segment_rejected,"reject log segment store ancestor symlink");
  check(manifest_rejected,"reject manifest store ancestor symlink");
  check(journal_rejected,"reject journal store ancestor symlink");
  check(coordination_lock_rejected,"reject coordination lock ancestor symlink");
 }
 std::error_code ancestor_link_cleanup_error;
 std::filesystem::remove_all(ancestor_link_root,ancestor_link_cleanup_error);
 check(!ancestor_link_cleanup_error,"remove storage ancestor symlink fixture");
#endif
 std::error_code store_link_cleanup_error;
 std::filesystem::remove_all(store_link_root,store_link_cleanup_error);
 check(!store_link_cleanup_error,"remove checkpoint and segment symlink test directory");
#else
 // Windows reparse points must be rejected after opening the path itself,
 // rather than following the link to an otherwise regular target file.
 const auto reparse_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-reparse-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto reparse_snapshot_dir=reparse_root/"snapshots";
 const auto reparse_checkpoint_dir=reparse_root/"checkpoints";
 const auto reparse_segment_dir=reparse_root/"segments";
 const auto reparse_manifest_dir=reparse_root/"manifests";
 {
  FileRegionStateSnapshotStore reparse_snapshots(reparse_snapshot_dir);
  FileRegionHandoffJournalCheckpointStore reparse_checkpoints(reparse_checkpoint_dir);
  FileRegionHandoffJournalLogSegmentStore reparse_segments(reparse_segment_dir);
  FileRegionHandoffJournalManifestStore reparse_manifests(reparse_manifest_dir);
  const auto target=reparse_root/"regular-target.bin";
  { std::ofstream output(target,std::ios::binary); output<<"regular target"; }
  const auto snapshot_link=reparse_snapshot_dir/"9101.dwss";
  const auto checkpoint_link=reparse_checkpoint_dir/"checkpoint-77.dwhc";
  const auto segment_link=reparse_segment_dir/"log-segment-77.dwhl";
  const auto manifest_link=reparse_manifest_dir/"manifest.active.dwhm";
  const DWORD link_flags=SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
  const bool snapshot_linked=CreateSymbolicLinkW(snapshot_link.c_str(),target.c_str(),link_flags)!=0;
  const bool checkpoint_linked=CreateSymbolicLinkW(checkpoint_link.c_str(),target.c_str(),link_flags)!=0;
  const bool segment_linked=CreateSymbolicLinkW(segment_link.c_str(),target.c_str(),link_flags)!=0;
  const bool manifest_linked=CreateSymbolicLinkW(manifest_link.c_str(),target.c_str(),link_flags)!=0;
  check(snapshot_linked,"create snapshot reparse fixture");
  check(checkpoint_linked,"create checkpoint reparse fixture");
  check(segment_linked,"create log segment reparse fixture");
  check(manifest_linked,"create manifest reparse fixture");
  if(snapshot_linked&&checkpoint_linked&&segment_linked&&manifest_linked) {
   StoredRegionStateSnapshot snapshot_out;
   RegionHandoffJournalCheckpoint checkpoint_out;
   RegionHandoffJournalLogSegment segment_out;
   std::vector<RegionHandoffJournalManifest> manifest_out;
   check(!reparse_snapshots.read(9101,snapshot_out),
         "reject snapshot reparse point");
   check(reparse_checkpoints.load_result(77,checkpoint_out)==FileRegionHandoffJournalLoadResult::IoError,
         "reject checkpoint reparse point");
   check(reparse_segments.load_result(77,0,0,segment_out)==FileRegionHandoffJournalLoadResult::IoError,
         "reject log segment reparse point");
   check(reparse_manifests.load_candidates_result(manifest_out)==FileRegionHandoffJournalLoadResult::IoError,
         "reject manifest reparse point");
  }
 }
 std::error_code reparse_cleanup_error;
 std::filesystem::remove_all(reparse_root,reparse_cleanup_error);
 check(!reparse_cleanup_error,"remove reparse rejection test directory");

 // All file-backed stores must reject a final directory component that is
 // itself a directory symlink/reparse point, on Windows as well as POSIX.
 const auto directory_link_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-directory-links-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto directory_link_target=directory_link_root/"real-store";
 const auto directory_link_path=directory_link_root/"store-link";
 std::filesystem::create_directories(directory_link_target);
 const bool directory_link_created=CreateSymbolicLinkW(
  directory_link_path.c_str(),directory_link_target.c_str(),
  SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE|SYMBOLIC_LINK_FLAG_DIRECTORY)!=0;
 check(directory_link_created,"create store directory reparse fixture");
 if(directory_link_created) {
  bool snapshot_rejected=false,checkpoint_rejected=false,segment_rejected=false,manifest_rejected=false;
  try { FileRegionStateSnapshotStore store(directory_link_path); } catch(const std::exception&) { snapshot_rejected=true; }
  try { FileRegionHandoffJournalCheckpointStore store(directory_link_path); } catch(const std::exception&) { checkpoint_rejected=true; }
  try { FileRegionHandoffJournalLogSegmentStore store(directory_link_path); } catch(const std::exception&) { segment_rejected=true; }
  try { FileRegionHandoffJournalManifestStore store(directory_link_path); } catch(const std::exception&) { manifest_rejected=true; }
  check(snapshot_rejected,"reject snapshot store directory reparse point");
  check(checkpoint_rejected,"reject checkpoint store directory reparse point");
  check(segment_rejected,"reject log segment store directory reparse point");
  check(manifest_rejected,"reject manifest store directory reparse point");
 }

 // Ancestor reparse points must be rejected before creating/opening a store.
 const auto ancestor_link_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-store-ancestor-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto ancestor_target=ancestor_link_root/"real-parent";
 const auto ancestor_link=ancestor_link_root/"parent-link";
 std::filesystem::create_directories(ancestor_target);
 const bool ancestor_link_created=CreateSymbolicLinkW(
  ancestor_link.c_str(),ancestor_target.c_str(),
  SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE|SYMBOLIC_LINK_FLAG_DIRECTORY)!=0;
 check(ancestor_link_created,"create storage ancestor reparse fixture");
 if(ancestor_link_created) {
  bool snapshot_rejected=false,checkpoint_rejected=false,segment_rejected=false,manifest_rejected=false;
  bool journal_rejected=false,coordination_lock_rejected=false;
  try { FileRegionStateSnapshotStore store(ancestor_link/"snapshots"); }
  catch(const std::exception&) { snapshot_rejected=true; }
  try { FileRegionHandoffJournalCheckpointStore store(ancestor_link/"checkpoints"); }
  catch(const std::exception&) { checkpoint_rejected=true; }
  try { FileRegionHandoffJournalLogSegmentStore store(ancestor_link/"segments"); }
  catch(const std::exception&) { segment_rejected=true; }
  try { FileRegionHandoffJournalManifestStore store(ancestor_link/"manifests"); }
  catch(const std::exception&) { manifest_rejected=true; }
  try { FileRegionHandoffJournalStore store(ancestor_link/"journal.log"); }
  catch(const std::exception&) { journal_rejected=true; }
  try { FileRegionHandoffJournalCoordinationLock store(ancestor_link/"journal.lock"); }
  catch(const std::exception&) { coordination_lock_rejected=true; }
  bool snapshot_traversal_rejected=false,checkpoint_traversal_rejected=false;
  bool segment_traversal_rejected=false,manifest_traversal_rejected=false;
  bool journal_traversal_rejected=false,coordination_lock_traversal_rejected=false;
  try { FileRegionStateSnapshotStore store(ancestor_link/".."/"snapshots"); }
  catch(const std::exception&) { snapshot_traversal_rejected=true; }
  try { FileRegionHandoffJournalCheckpointStore store(ancestor_link/".."/"checkpoints"); }
  catch(const std::exception&) { checkpoint_traversal_rejected=true; }
  try { FileRegionHandoffJournalLogSegmentStore store(ancestor_link/".."/"segments"); }
  catch(const std::exception&) { segment_traversal_rejected=true; }
  try { FileRegionHandoffJournalManifestStore store(ancestor_link/".."/"manifests"); }
  catch(const std::exception&) { manifest_traversal_rejected=true; }
  try { FileRegionHandoffJournalStore store(ancestor_link/".."/"journal.log"); }
  catch(const std::exception&) { journal_traversal_rejected=true; }
  try { FileRegionHandoffJournalCoordinationLock store(ancestor_link/".."/"journal.lock"); }
  catch(const std::exception&) { coordination_lock_traversal_rejected=true; }
  check(snapshot_rejected,"reject snapshot store ancestor reparse point");
  check(checkpoint_rejected,"reject checkpoint store ancestor reparse point");
  check(segment_rejected,"reject log segment store ancestor reparse point");
  check(manifest_rejected,"reject manifest store ancestor reparse point");
  check(journal_rejected,"reject journal store ancestor reparse point");
  check(coordination_lock_rejected,"reject coordination lock ancestor reparse point");
  check(snapshot_traversal_rejected,"reject snapshot reparse point before parent traversal");
  check(checkpoint_traversal_rejected,"reject checkpoint reparse point before parent traversal");
  check(segment_traversal_rejected,"reject log segment reparse point before parent traversal");
  check(manifest_traversal_rejected,"reject manifest reparse point before parent traversal");
  check(journal_traversal_rejected,"reject journal reparse point before parent traversal");
  check(coordination_lock_traversal_rejected,"reject coordination lock reparse point before parent traversal");
  // A real directory followed by `..` is valid and must not be rejected as a reparse point.
  const auto ordinary_parent_child=ancestor_target/"child";
  std::filesystem::create_directories(ordinary_parent_child);
  bool ordinary_parent_accepted=false;
  try {
   FileRegionStateSnapshotStore snapshots(ordinary_parent_child/".."/"snapshots");
   FileRegionHandoffJournalCheckpointStore checkpoints(ordinary_parent_child/".."/"checkpoints");
   FileRegionHandoffJournalLogSegmentStore segments(ordinary_parent_child/".."/"segments");
   FileRegionHandoffJournalManifestStore manifests(ordinary_parent_child/".."/"manifests");
   FileRegionHandoffJournalStore journal_store(ordinary_parent_child/".."/"journal.log");
   FileRegionHandoffJournalCoordinationLock coordination_lock(ordinary_parent_child/".."/"journal.lock");
   ordinary_parent_accepted=true;
  } catch(const std::exception&) {}
  check(ordinary_parent_accepted,
        "allow ordinary parent traversal in all Windows store paths");
 }
 std::error_code ancestor_link_cleanup_error;
 std::filesystem::remove_all(ancestor_link_root,ancestor_link_cleanup_error);
 check(!ancestor_link_cleanup_error,"remove storage ancestor reparse fixture");
 std::error_code directory_link_cleanup_error;
 std::filesystem::remove_all(directory_link_root,directory_link_cleanup_error);
 check(!directory_link_cleanup_error,"remove store directory reparse fixture");
#endif
 MemoryStore store;RegionHandoffJournal journal;RegionHandoffJournalRecord r;
 r.transfer_id=9001;r.region={7};r.source={10};r.target={20};r.source_epoch=12;

 // Record codec failures must not leak partially decoded fields to callers.
 auto codec_record=r;codec_record.sequence=1;
 auto codec_record_bytes=RegionHandoffJournalCodec::encode(codec_record);
 RegionHandoffJournalRecord preserved_record=r;
 preserved_record.sequence=77;preserved_record.transfer_id=9077;
 preserved_record.snapshot_sequence=88;preserved_record.event=RegionHandoffJournalEvent::SnapshotStaged;
 auto refresh_record_checksum=[](std::vector<std::uint8_t>& bytes) {
    const auto sum=region_handoff_journal_detail::checksum(
        std::span<const std::uint8_t>(bytes.data(),bytes.size()-8));
    for(int i=0;i<8;++i)bytes[bytes.size()-8+static_cast<std::size_t>(i)]=
        static_cast<std::uint8_t>(sum>>(56-8*i));
 };
 if(codec_record_bytes){
  auto truncated_record=*codec_record_bytes;
  truncated_record.pop_back();
  auto truncated_output=preserved_record;
  check(!RegionHandoffJournalCodec::decode(truncated_record,truncated_output)&&
        RegionHandoffJournalCodec::encode(truncated_output)==
            RegionHandoffJournalCodec::encode(preserved_record),
        "preserve caller record output when encoded input is truncated");
  auto wrong_magic=*codec_record_bytes;
  wrong_magic[0]^=1;refresh_record_checksum(wrong_magic);
  auto magic_output=preserved_record;
  check(!RegionHandoffJournalCodec::decode(wrong_magic,magic_output)&&
        RegionHandoffJournalCodec::encode(magic_output)==
            RegionHandoffJournalCodec::encode(preserved_record),
        "preserve caller record output when magic validation fails");
  auto checksum_damaged=*codec_record_bytes;checksum_damaged.back()^=1;
  auto checksum_output=preserved_record;
  check(!RegionHandoffJournalCodec::decode(checksum_damaged,checksum_output)&&
        RegionHandoffJournalCodec::encode(checksum_output)==
            RegionHandoffJournalCodec::encode(preserved_record),
        "preserve caller record output when checksum validation fails");
  auto unsupported_version=*codec_record_bytes;
  unsupported_version[4]=2;refresh_record_checksum(unsupported_version);
  auto version_output=preserved_record;
  check(!RegionHandoffJournalCodec::decode(unsupported_version,version_output)&&
        RegionHandoffJournalCodec::encode(version_output)==
            RegionHandoffJournalCodec::encode(preserved_record),
        "preserve caller record output when version validation fails");
  auto nonzero_reserved=*codec_record_bytes;
  nonzero_reserved[5]=1;refresh_record_checksum(nonzero_reserved);
  auto reserved_output=preserved_record;
  check(!RegionHandoffJournalCodec::decode(nonzero_reserved,reserved_output)&&
        RegionHandoffJournalCodec::encode(reserved_output)==
            RegionHandoffJournalCodec::encode(preserved_record),
        "preserve caller record output when reserved header byte is nonzero");
  auto invalid_event=*codec_record_bytes;
  invalid_event[56]=0xff;refresh_record_checksum(invalid_event);
  auto event_output=preserved_record;
  check(!RegionHandoffJournalCodec::decode(invalid_event,event_output)&&
        RegionHandoffJournalCodec::encode(event_output)==
            RegionHandoffJournalCodec::encode(preserved_record),
        "preserve caller record output when event value is invalid");
 }
 check(journal.append(store,r),"append begin");
 auto reused_id=r;reused_id.region={8};
 check(!journal.append(store,reused_id),"reject transfer ID reuse for another region");
 auto snapshot=r;snapshot.event=RegionHandoffJournalEvent::SnapshotStaged;snapshot.snapshot_sequence=40;
 check(journal.append(store,snapshot),"append snapshot milestone");
 auto freeze_intent=snapshot;freeze_intent.event=RegionHandoffJournalEvent::SourceFreezeIntent;
 check(journal.append(store,freeze_intent),"persist source-freeze intent before source mutation");
 auto frozen=freeze_intent;frozen.event=RegionHandoffJournalEvent::SourceFrozen;
 check(journal.append(store,frozen),"append completed source freeze");
 auto sealed=frozen;sealed.event=RegionHandoffJournalEvent::FinalDeltaSealed;sealed.final_delta_sequence=44;
 check(journal.append(store,sealed),"append final delta seal");
 auto intent=sealed;intent.event=RegionHandoffJournalEvent::AuthorityCommitIntent;check(journal.append(store,intent),"append commit intent");
 auto committed=intent;committed.event=RegionHandoffJournalEvent::AuthorityCommitted;check(journal.append(store,committed),"append authority committed");
 auto active=committed;active.event=RegionHandoffJournalEvent::Activated;check(journal.append(store,active),"append activation");
 RegionHandoffJournal recovered;check(recovered.recover(store),"recover journal");
 auto latest=recovered.latest(9001,{7},{10},{20},12);
 check(latest&&latest->event==RegionHandoffJournalEvent::Activated&&latest->final_delta_sequence==44,"restore latest transfer milestone");
 check(recovered.next_sequence()==journal.next_sequence(),"restore global sequence");
 MemoryStore failed;failed.outcome=RegionHandoffJournalAppendResult::NotWritten;RegionHandoffJournal no_advance;
 check(!no_advance.append(failed,r)&&no_advance.next_sequence()==1&&no_advance.transfer_count()==0&&!no_advance.recovery_required(),"definite non-write does not advance or poison state");
 MemoryStore ambiguous;ambiguous.outcome=RegionHandoffJournalAppendResult::Indeterminate;RegionHandoffJournal uncertain;
 check(!uncertain.append(ambiguous,r)&&uncertain.recovery_required()&&uncertain.next_sequence()==1,"ambiguous append blocks further writes");
 check(!uncertain.append(ambiguous,r)&&ambiguous.records.size()==1,"blocked journal does not duplicate ambiguous record");
 check(uncertain.recover(ambiguous)&&!uncertain.recovery_required()&&uncertain.next_sequence()==2,"recovery resolves an ambiguously completed append");
 auto recovered_begin=uncertain.latest(9001,{7},{10},{20},12);
 check(recovered_begin&&recovered_begin->event==RegionHandoffJournalEvent::Begun,"recovery discovers record that reached durable store");
 MemoryStore collision_store;RegionHandoffJournal collision_seed;
 check(collision_seed.append(collision_store,r),"seed transfer identity for recovery collision");
 auto collision=reused_id;collision.sequence=2;
 auto collision_bytes=RegionHandoffJournalCodec::encode(collision);
 check(collision_bytes.has_value(),"encode conflicting transfer identity record");
 if(collision_bytes)collision_store.records.push_back(*collision_bytes);
 RegionHandoffJournal collision_recovery;
 check(!collision_recovery.recover(collision_store)&&collision_recovery.recovery_required(),
       "reject reused transfer ID across regions during recovery");
 auto damaged=store;damaged.records.front().back()^=1;RegionHandoffJournal bad;
 check(!bad.recover(damaged)&&bad.recovery_required(),"reject checksum damage and keep writes blocked");
 check(!bad.append(damaged,r),"corrupt recovery cannot be followed by append");
 MemoryStore unreadable;unreadable.read_ok=false;RegionHandoffJournal read_failure;
 check(!read_failure.recover(unreadable)&&read_failure.recovery_required(),"failed recovery read poisons journal");
 unreadable.read_ok=true;
 check(read_failure.recover(unreadable)&&!read_failure.recovery_required(),"successful full scan clears recovery block");
 MemoryStore invalid;RegionHandoffJournal transitions;check(transitions.append(invalid,r),"seed legal begin");
 auto skipped=r;skipped.event=RegionHandoffJournalEvent::AuthorityCommitted;skipped.snapshot_sequence=1;
 check(!transitions.append(invalid,skipped),"reject illegal transition");
 MemoryStore abort_store;RegionHandoffJournal abort_journal;check(abort_journal.append(abort_store,r),"seed abort");
 auto aborted=r;aborted.event=RegionHandoffJournalEvent::Aborted;
 check(abort_journal.append(abort_store,aborted),"allow pre-fence abort without snapshot");

 // Persist the abort decision before completing the terminal tombstone.
 // Recovery must retain the snapshot identity and finish in the Aborted state.
 MemoryStore abort_intent_store;
 RegionHandoffJournal abort_intent_journal;
 auto abort_begin=r;
 check(abort_intent_journal.append(abort_intent_store,abort_begin),
       "seed transfer before durable abort intent");
 auto abort_snapshot=abort_begin;
 abort_snapshot.event=RegionHandoffJournalEvent::SnapshotStaged;
 abort_snapshot.snapshot_sequence=40;
 check(abort_intent_journal.append(abort_intent_store,abort_snapshot),
       "stage snapshot before abort intent");
 auto durable_abort_intent=abort_snapshot;
 durable_abort_intent.event=RegionHandoffJournalEvent::AbortIntent;
 check(abort_intent_journal.append(abort_intent_store,durable_abort_intent),
       "persist abort intent before terminal abort");
 auto durable_aborted=durable_abort_intent;
 durable_aborted.event=RegionHandoffJournalEvent::Aborted;
 check(abort_intent_journal.append(abort_intent_store,durable_aborted),
       "complete durable abort intent");
 RegionHandoffJournal abort_intent_recovery;
 const bool abort_intent_recovered=abort_intent_recovery.recover(abort_intent_store);
 const auto recovered_aborted=abort_intent_recovered?
     abort_intent_recovery.latest(9001,{7},{10},{20},12):std::nullopt;
 check(abort_intent_recovered&&!abort_intent_recovery.recovery_required()&&
       abort_intent_recovery.next_sequence()==5&&abort_intent_recovery.transfer_count()==1&&
       recovered_aborted&&recovered_aborted->event==RegionHandoffJournalEvent::Aborted&&
       recovered_aborted->snapshot_sequence==40,
       "recover completed abort intent as terminal tombstone while preserving staged snapshot");

 // A crash after AbortIntent but before source release completion must not be
 // mistaken for a completed abort. Preserve the pending intent for host reconciliation.
 MemoryStore pending_abort_store;
 RegionHandoffJournal pending_abort_journal;
 auto pending_begin=r;
 check(pending_abort_journal.append(pending_abort_store,pending_begin),
       "seed transfer before interrupted abort");
 auto pending_snapshot=pending_begin;
 pending_snapshot.event=RegionHandoffJournalEvent::SnapshotStaged;
 pending_snapshot.snapshot_sequence=41;
 check(pending_abort_journal.append(pending_abort_store,pending_snapshot),
       "stage snapshot before interrupted abort");
 auto pending_intent=pending_snapshot;
 pending_intent.event=RegionHandoffJournalEvent::AbortIntent;
 check(pending_abort_journal.append(pending_abort_store,pending_intent),
       "persist abort intent before simulated process interruption");
 RegionHandoffJournal pending_abort_recovery;
 const bool pending_abort_recovered=pending_abort_recovery.recover(pending_abort_store);
 const auto recovered_pending_abort=pending_abort_recovered?
     pending_abort_recovery.latest(9001,{7},{10},{20},12):std::nullopt;
 check(pending_abort_recovered&&!pending_abort_recovery.recovery_required()&&
       pending_abort_recovery.next_sequence()==4&&pending_abort_recovery.transfer_count()==1&&
       recovered_pending_abort&&
       recovered_pending_abort->event==RegionHandoffJournalEvent::AbortIntent&&
       recovered_pending_abort->snapshot_sequence==41,
       "recover interrupted abort as pending intent without falsely completing source release");

 // The journal-wide lock excludes a second independent process handle.
 const auto coordination_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-coordination-lock-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCoordinationLock first(coordination_root/"journal.lock");
  FileRegionHandoffJournalCoordinationLock second(coordination_root/"journal.lock");
  check(first.try_lock_result()==FileRegionHandoffJournalLockResult::Acquired&&first.owns_lock(),
        "first coordination lock acquisition");
  check(second.try_lock_result()==FileRegionHandoffJournalLockResult::Busy&&!second.owns_lock(),
        "second coordination lock reports busy");
  check(first.try_lock_result()==FileRegionHandoffJournalLockResult::AlreadyOwned,
        "repeated acquisition reports already owned");
  first.unlock();
  check(second.try_lock_result()==FileRegionHandoffJournalLockResult::Acquired&&second.owns_lock(),
        "coordination lock can be acquired after release");
  second.unlock();
  check(second.lock()==FileRegionHandoffJournalLockResult::Acquired&&second.owns_lock(),
        "blocking coordination lock acquisition");
  check(second.lock()==FileRegionHandoffJournalLockResult::AlreadyOwned,
        "blocking acquisition reports already owned");
 }
 // Separate journal objects must refresh durable sequence and transfer identity
 // state under the shared lock before appending. This models two server processes
 // that started with empty in-memory journals but share one file-backed journal.
 const auto multi_writer_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-multi-writer-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalStore durable_store(multi_writer_root/"journal.bin");
  FileRegionHandoffJournalCoordinationLock writer_a_lock(multi_writer_root/"journal.lock");
  FileRegionHandoffJournalCoordinationLock writer_b_lock(multi_writer_root/"journal.lock");
  RegionHandoffJournal writer_a;
  RegionHandoffJournal writer_b;
  auto first_record=r;
  first_record.transfer_id=9101;
  check(writer_a_lock.lock()==FileRegionHandoffJournalLockResult::Acquired&&
        writer_a.append(durable_store,first_record,&writer_a_lock),
        "first durable writer appends sequence one under journal lock");
  writer_a_lock.unlock();
  check(writer_b_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "second durable writer acquires shared journal lock");
  auto conflicting_record=r;
  conflicting_record.transfer_id=9101;
  conflicting_record.region={8};
  check(!writer_b.append(durable_store,conflicting_record,&writer_b_lock),
        "second writer rejects transfer ID reused for a different region");
  auto second_record=r;
  second_record.transfer_id=9102;
  check(writer_b.append(durable_store,second_record,&writer_b_lock),
        "second durable writer refreshes journal before appending");
  writer_b_lock.unlock();
  RegionHandoffJournal multi_writer_recovery;
  check(multi_writer_recovery.recover(durable_store)&&
        multi_writer_recovery.next_sequence()==3&&
        multi_writer_recovery.latest(9101,{7},{10},{20},12)->sequence==1&&
        multi_writer_recovery.latest(9102,{7},{10},{20},12)->sequence==2,
        "multiple journal writers preserve contiguous global sequence");
 }
 std::error_code multi_writer_cleanup_error;
 std::filesystem::remove_all(multi_writer_root,multi_writer_cleanup_error);
 check(!multi_writer_cleanup_error,"remove multi-writer journal test directory");

 std::error_code coordination_cleanup_error;
 std::filesystem::remove_all(coordination_root,coordination_cleanup_error);
 check(!coordination_cleanup_error,"remove coordination lock test directory");

 // Recovery diagnostics identify the first bad physical record.
 auto make_begin_bytes=[&](std::uint64_t seq,std::uint64_t id=9001) {
    auto item=r;item.sequence=seq;item.transfer_id=id;
    return RegionHandoffJournalCodec::encode(item);
 };
 MemoryStore gap_store;
 auto seq1=make_begin_bytes(1);auto seq3=make_begin_bytes(3,9002);
 if(seq1&&seq3)gap_store.records={*seq1,*seq3};
 RegionHandoffJournal gap_recovery;
 check(!gap_recovery.recover(gap_store)&&gap_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::SequenceDiscontinuity&&gap_recovery.failed_record_index()==2&&gap_recovery.failed_sequence()==3,"diagnose non-contiguous global sequence at second record");
 MemoryStore duplicate_sequence_store;
 auto duplicate1=make_begin_bytes(1);auto duplicate_again=make_begin_bytes(1,9002);
 if(duplicate1&&duplicate_again)duplicate_sequence_store.records={*duplicate1,*duplicate_again};
 RegionHandoffJournal duplicate_sequence_recovery;
 check(!duplicate_sequence_recovery.recover(duplicate_sequence_store)&&duplicate_sequence_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::SequenceDiscontinuity&&duplicate_sequence_recovery.failed_record_index()==2,"diagnose duplicate global sequence");
 MemoryStore truncated_store;
 if(seq1)truncated_store.records.push_back(*seq1);
 truncated_store.records.push_back(std::vector<std::uint8_t>{0x44,0x57,0x48});
 RegionHandoffJournal truncated_recovery;
 check(!truncated_recovery.recover(truncated_store)&&truncated_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::CorruptRecord&&truncated_recovery.failed_record_index()==2,"diagnose truncated journal record after valid prefix");
 MemoryStore identity_store;
 auto identity1=make_begin_bytes(1,9001);
 auto identity2_record=r;identity2_record.sequence=2;identity2_record.region={8};
 auto identity2=RegionHandoffJournalCodec::encode(identity2_record);
 if(identity1&&identity2)identity_store.records={*identity1,*identity2};
 RegionHandoffJournal identity_recovery;
 check(!identity_recovery.recover(identity_store)&&identity_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::TransferIdentityConflict&&identity_recovery.failed_record_index()==2,"diagnose transfer identity mutation");
 MemoryStore interrupted_prefix;
 auto prefix_begin=make_begin_bytes(1);
 auto prefix_snapshot=r;prefix_snapshot.sequence=2;prefix_snapshot.event=RegionHandoffJournalEvent::SnapshotStaged;prefix_snapshot.snapshot_sequence=40;
 auto prefix_snapshot_bytes=RegionHandoffJournalCodec::encode(prefix_snapshot);
 if(prefix_begin&&prefix_snapshot_bytes)interrupted_prefix.records={*prefix_begin,*prefix_snapshot_bytes};
 RegionHandoffJournal prefix_recovery;
 const auto prefix_ok=prefix_recovery.recover(interrupted_prefix);
 const auto prefix_latest=prefix_recovery.latest(9001,{7},{10},{20},12);
 check(prefix_ok&&prefix_latest&&prefix_latest->event==RegionHandoffJournalEvent::SnapshotStaged&&prefix_recovery.next_sequence()==3,"accept valid interrupted prefix and preserve next append sequence");
 // Checkpoint capture requires the journal-wide lock and a trusted state.
 RegionHandoffJournal empty_journal;
 MemoryStore empty_checkpoint_store;
 const auto checkpoint_capture_lock_path=std::filesystem::temp_directory_path()/
  ("dwe-handoff-checkpoint-capture-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count())+".lock");
 std::optional<RegionHandoffJournalCheckpoint> captured_empty,captured_checkpoint;
 {
  FileRegionHandoffJournalCoordinationLock checkpoint_capture_lock(checkpoint_capture_lock_path);
  check(!empty_journal.create_checkpoint(1,empty_checkpoint_store,checkpoint_capture_lock),
        "refuse checkpoint capture without journal-wide lock ownership");
  check(checkpoint_capture_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire journal-wide lock for checkpoint capture");
  captured_empty=empty_journal.create_checkpoint(1,empty_checkpoint_store,checkpoint_capture_lock);
  check(captured_empty&&captured_empty->last_global_sequence==0&&
        captured_empty->latest_records.empty(),"capture empty journal checkpoint while locked");
  const auto reads_before_zero_generation=empty_checkpoint_store.read_calls;
  check(!empty_journal.create_checkpoint(0,empty_checkpoint_store,checkpoint_capture_lock)&&
        empty_checkpoint_store.read_calls==reads_before_zero_generation&&
        !empty_journal.recovery_required()&&empty_journal.next_sequence()==1,
        "reject zero checkpoint generation before touching journal state");
  check(!bad.create_checkpoint(2,damaged,checkpoint_capture_lock),
        "refuse checkpoint capture while recovery is required");
  captured_checkpoint=journal.create_checkpoint(7,store,checkpoint_capture_lock);
  check(captured_checkpoint&&captured_checkpoint->last_global_sequence==8&&
        captured_checkpoint->latest_records.size()==1,
        "capture original terminal transfer checkpoint");

  // Exercise stale-cache refresh on an independent journal so this regression
  // does not mutate the fixture used by the checkpoint codec and recovery tests.
  MemoryStore refreshed_store;
  refreshed_store.records=store.records;
  RegionHandoffJournal stale_journal;
  check(stale_journal.recover(refreshed_store),"recover stale journal view before external append");
  MemoryStore external_writer;
  external_writer.records=refreshed_store.records;
  RegionHandoffJournal external_journal;
  check(external_journal.recover(external_writer),"recover external writer view before append");
  auto external_begin=r;external_begin.transfer_id=9002;
  check(external_journal.append(external_writer,external_begin),"append concurrent transfer through external writer");
  refreshed_store.records=external_writer.records;
  const auto refreshed_checkpoint=stale_journal.create_checkpoint(
      8,refreshed_store,checkpoint_capture_lock);
  check(refreshed_checkpoint&&refreshed_checkpoint->last_global_sequence==9&&
        refreshed_checkpoint->latest_records.size()==2,
        "refresh durable journal state before checkpoint capture");
 }
 std::error_code checkpoint_capture_lock_cleanup_error;
 std::filesystem::remove(checkpoint_capture_lock_path,checkpoint_capture_lock_cleanup_error);
 check(!checkpoint_capture_lock_cleanup_error,"remove checkpoint capture lock fixture");

 // Checkpoint codec round-trips the latest state while retaining terminal ID tombstones.
 RegionHandoffJournalCheckpoint empty_checkpoint{1,0,{}};
 auto empty_checkpoint_bytes=RegionHandoffJournalCheckpointCodec::encode(empty_checkpoint);
 RegionHandoffJournalCheckpoint empty_checkpoint_decoded;
 check(empty_checkpoint_bytes&&RegionHandoffJournalCheckpointCodec::decode(*empty_checkpoint_bytes,empty_checkpoint_decoded)&&
       empty_checkpoint_decoded.generation==1&&empty_checkpoint_decoded.last_global_sequence==0&&
       empty_checkpoint_decoded.latest_records.empty(),"round-trip empty checkpoint");
 check(captured_checkpoint&&captured_checkpoint->last_global_sequence==journal.next_sequence()-1&&
       captured_checkpoint->latest_records.size()==journal.transfer_count(),
       "capture consistent checkpoint from journal state");
 RegionHandoffJournalCheckpoint checkpoint=captured_checkpoint
     ? *captured_checkpoint : RegionHandoffJournalCheckpoint{};
 auto checkpoint_bytes=RegionHandoffJournalCheckpointCodec::encode(checkpoint);
 RegionHandoffJournalCheckpoint checkpoint_decoded;
 check(checkpoint_bytes&&RegionHandoffJournalCheckpointCodec::decode(*checkpoint_bytes,checkpoint_decoded)&&
       checkpoint_decoded.generation==7&&checkpoint_decoded.last_global_sequence==checkpoint.last_global_sequence&&
       checkpoint_decoded.latest_records.size()==1&&
       checkpoint_decoded.latest_records.front().event==RegionHandoffJournalEvent::Activated,
       "round-trip terminal transfer checkpoint tombstone");
 auto checkpoint_begin=r;checkpoint_begin.sequence=1;
 auto checkpoint_other=r;checkpoint_other.sequence=2;checkpoint_other.transfer_id=9002;
 RegionHandoffJournalCheckpoint two_transfer_checkpoint{2,2,{checkpoint_begin,checkpoint_other}};
 // AbortIntent is recoverable, but its eventual outcome must be explicit in the suffix.
 // Exercise both legal resolutions from the same checkpoint boundary.
 auto abort_checkpoint_first=checkpoint_begin;
 abort_checkpoint_first.event=RegionHandoffJournalEvent::AbortIntent;
 abort_checkpoint_first.snapshot_sequence=40;
 auto abort_checkpoint_second=checkpoint_other;
 abort_checkpoint_second.event=RegionHandoffJournalEvent::AbortIntent;
 abort_checkpoint_second.snapshot_sequence=41;
 RegionHandoffJournalCheckpoint abort_resolution_checkpoint{
     3,2,{abort_checkpoint_first,abort_checkpoint_second}};
 auto complete_abort_suffix=abort_checkpoint_first;
 complete_abort_suffix.sequence=3;
 complete_abort_suffix.event=RegionHandoffJournalEvent::Aborted;
 auto reconcile_abort_suffix=abort_checkpoint_second;
 reconcile_abort_suffix.sequence=4;
 reconcile_abort_suffix.event=RegionHandoffJournalEvent::ReconciliationRequired;
 MemoryStore abort_resolution_suffix;
 const auto complete_abort_bytes=RegionHandoffJournalCodec::encode(complete_abort_suffix);
 const auto reconcile_abort_bytes=RegionHandoffJournalCodec::encode(reconcile_abort_suffix);
 if(complete_abort_bytes)abort_resolution_suffix.records.push_back(*complete_abort_bytes);
 if(reconcile_abort_bytes)abort_resolution_suffix.records.push_back(*reconcile_abort_bytes);
 RegionHandoffJournal abort_resolution_recovery;
 const bool abort_resolutions_recovered=abort_resolution_recovery.recover_from_checkpoint(
     abort_resolution_checkpoint,abort_resolution_suffix);
 const auto completed_abort=abort_resolutions_recovered?
     abort_resolution_recovery.latest(9001,{7},{10},{20},12):std::nullopt;
 const auto reconciled_abort=abort_resolutions_recovered?
     abort_resolution_recovery.latest(9002,{7},{10},{20},12):std::nullopt;
 check(complete_abort_bytes&&reconcile_abort_bytes&&abort_resolutions_recovered&&
       !abort_resolution_recovery.recovery_required()&&
       abort_resolution_recovery.next_sequence()==5&&abort_resolution_recovery.transfer_count()==2&&
       completed_abort&&completed_abort->event==RegionHandoffJournalEvent::Aborted&&
       completed_abort->snapshot_sequence==40&&
       reconciled_abort&&reconciled_abort->event==RegionHandoffJournalEvent::ReconciliationRequired&&
       reconciled_abort->snapshot_sequence==41,
       "replay both legal resolutions of checkpointed abort intents");
 auto canonical_checkpoint=RegionHandoffJournalCheckpointCodec::encode(two_transfer_checkpoint);
 RegionHandoffJournalCheckpoint canonical_decoded;
 check(canonical_checkpoint&&RegionHandoffJournalCheckpointCodec::decode(*canonical_checkpoint,canonical_decoded)&&
       canonical_decoded.latest_records.size()==2&&canonical_decoded.latest_records[0].transfer_id==9001&&
       canonical_decoded.latest_records[1].transfer_id==9002,
       "checkpoint encoding canonicalizes transfer ID order");
 auto refresh_checkpoint_checksum=[](std::vector<std::uint8_t>& bytes) {
    const auto sum=region_handoff_journal_detail::checksum(
        std::span<const std::uint8_t>(bytes.data(),bytes.size()-8));
    for (int i=0;i<8;++i) bytes[bytes.size()-8+static_cast<std::size_t>(i)]=
        static_cast<std::uint8_t>(sum>>(56-8*i));
 };
 if(canonical_checkpoint){
   auto damaged_checkpoint=*canonical_checkpoint;damaged_checkpoint.back()^=1;
   RegionHandoffJournalCheckpoint ignored_checkpoint;
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,ignored_checkpoint),
         "reject checkpoint checksum damage");
   const RegionHandoffJournalCheckpoint unchanged_checkpoint{901,902,{r}};
   auto preserved_checkpoint=unchanged_checkpoint;
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,preserved_checkpoint)&&
         RegionHandoffJournalCheckpointCodec::encode(preserved_checkpoint)==
             RegionHandoffJournalCheckpointCodec::encode(unchanged_checkpoint),
         "preserve caller checkpoint output when checksum validation fails");
   damaged_checkpoint=*canonical_checkpoint;
   damaged_checkpoint[7]=2;refresh_checkpoint_checksum(damaged_checkpoint);
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,preserved_checkpoint)&&
         RegionHandoffJournalCheckpointCodec::encode(preserved_checkpoint)==
             RegionHandoffJournalCheckpointCodec::encode(unchanged_checkpoint),
         "preserve caller checkpoint output when version validation fails");
   damaged_checkpoint=*canonical_checkpoint;damaged_checkpoint[7]=2;refresh_checkpoint_checksum(damaged_checkpoint);
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,ignored_checkpoint),
         "reject unsupported checkpoint version");
   damaged_checkpoint=*canonical_checkpoint;
   damaged_checkpoint.insert(damaged_checkpoint.end()-8,0);refresh_checkpoint_checksum(damaged_checkpoint);
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,ignored_checkpoint),
         "reject checkpoint trailing payload byte");
   damaged_checkpoint=*canonical_checkpoint;damaged_checkpoint[0]^=1;refresh_checkpoint_checksum(damaged_checkpoint);
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,preserved_checkpoint)&&
         RegionHandoffJournalCheckpointCodec::encode(preserved_checkpoint)==
             RegionHandoffJournalCheckpointCodec::encode(unchanged_checkpoint),
         "preserve caller checkpoint output when magic validation fails");
   damaged_checkpoint=*canonical_checkpoint;damaged_checkpoint[31]=3;refresh_checkpoint_checksum(damaged_checkpoint);

   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,ignored_checkpoint),
         "reject checkpoint count and payload length mismatch");
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,preserved_checkpoint)&&
         RegionHandoffJournalCheckpointCodec::encode(preserved_checkpoint)==
             RegionHandoffJournalCheckpointCodec::encode(unchanged_checkpoint),
         "preserve caller checkpoint output when record count mismatches payload");
   damaged_checkpoint=*canonical_checkpoint;
   for(std::size_t i=0;i<88;++i)std::swap(damaged_checkpoint[32+i],damaged_checkpoint[120+i]);
   refresh_checkpoint_checksum(damaged_checkpoint);
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,ignored_checkpoint),
         "reject non-canonical checkpoint transfer ordering");
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,preserved_checkpoint)&&
         RegionHandoffJournalCheckpointCodec::encode(preserved_checkpoint)==
             RegionHandoffJournalCheckpointCodec::encode(unchanged_checkpoint),
         "preserve caller checkpoint output when transfer ordering is non-canonical");
   damaged_checkpoint=*canonical_checkpoint;
   for(std::size_t i=8;i<16;++i)damaged_checkpoint[i]=0;
   refresh_checkpoint_checksum(damaged_checkpoint);
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,preserved_checkpoint)&&
         RegionHandoffJournalCheckpointCodec::encode(preserved_checkpoint)==
             RegionHandoffJournalCheckpointCodec::encode(unchanged_checkpoint),
         "preserve caller checkpoint output when generation is zero");
   damaged_checkpoint=*canonical_checkpoint;damaged_checkpoint[32+56]=0xff;
   const auto embedded_record_checksum=region_handoff_journal_detail::checksum(
       std::span<const std::uint8_t>(damaged_checkpoint.data()+32,80));
   for(int i=0;i<8;++i)damaged_checkpoint[32+80+static_cast<std::size_t>(i)]=
       static_cast<std::uint8_t>(embedded_record_checksum>>(56-8*i));
   refresh_checkpoint_checksum(damaged_checkpoint);
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,preserved_checkpoint)&&
         RegionHandoffJournalCheckpointCodec::encode(preserved_checkpoint)==
             RegionHandoffJournalCheckpointCodec::encode(unchanged_checkpoint),
         "preserve caller checkpoint output when embedded record event is invalid");
   damaged_checkpoint=*canonical_checkpoint;
   damaged_checkpoint[32+80]^=1;
   refresh_checkpoint_checksum(damaged_checkpoint);
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,preserved_checkpoint)&&
         RegionHandoffJournalCheckpointCodec::encode(preserved_checkpoint)==
             RegionHandoffJournalCheckpointCodec::encode(unchanged_checkpoint),
         "preserve caller checkpoint output when embedded record checksum is invalid");
   damaged_checkpoint=*canonical_checkpoint;
   damaged_checkpoint[23]=3;
   refresh_checkpoint_checksum(damaged_checkpoint);
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,preserved_checkpoint)&&
         RegionHandoffJournalCheckpointCodec::encode(preserved_checkpoint)==
             RegionHandoffJournalCheckpointCodec::encode(unchanged_checkpoint),
         "preserve caller checkpoint output when latest sequence does not reach checkpoint base");
   damaged_checkpoint=*canonical_checkpoint;
   damaged_checkpoint[32+88+8+7]=1;
   const auto second_record_checksum=region_handoff_journal_detail::checksum(
       std::span<const std::uint8_t>(damaged_checkpoint.data()+32+88,80));
   for(int i=0;i<8;++i)damaged_checkpoint[32+88+80+static_cast<std::size_t>(i)]=
       static_cast<std::uint8_t>(second_record_checksum>>(56-8*i));
   refresh_checkpoint_checksum(damaged_checkpoint);
   check(!RegionHandoffJournalCheckpointCodec::decode(damaged_checkpoint,preserved_checkpoint)&&
         RegionHandoffJournalCheckpointCodec::encode(preserved_checkpoint)==
             RegionHandoffJournalCheckpointCodec::encode(unchanged_checkpoint),
         "preserve caller checkpoint output when embedded record sequence is duplicated");
 }
 auto invalid_generation=checkpoint;invalid_generation.generation=0;
 check(!RegionHandoffJournalCheckpointCodec::encode(invalid_generation),"reject zero checkpoint generation");
 auto invalid_sequence=two_transfer_checkpoint;invalid_sequence.last_global_sequence=3;
 check(!RegionHandoffJournalCheckpointCodec::encode(invalid_sequence),"reject checkpoint whose latest records do not reach base sequence");
 auto duplicate_identity=two_transfer_checkpoint;duplicate_identity.latest_records[1].transfer_id=9001;
 check(!RegionHandoffJournalCheckpointCodec::encode(duplicate_identity),"reject duplicate checkpoint transfer identity");
 auto duplicate_sequence=two_transfer_checkpoint;duplicate_sequence.latest_records[1].sequence=1;
 check(!RegionHandoffJournalCheckpointCodec::encode(duplicate_sequence),"reject duplicate checkpoint record sequence");
 auto empty_bad_sequence=empty_checkpoint;empty_bad_sequence.last_global_sequence=1;
 check(!RegionHandoffJournalCheckpointCodec::encode(empty_bad_sequence),"reject non-empty sequence with no checkpoint identities");

 // Restore from a validated checkpoint and replay only its contiguous suffix.
 MemoryStore suffix_store;
 auto suffix_record=r;suffix_record.sequence=checkpoint.last_global_sequence+1;
 suffix_record.transfer_id=9002;suffix_record.event=RegionHandoffJournalEvent::Begun;
 auto suffix_bytes=RegionHandoffJournalCodec::encode(suffix_record);
 if(suffix_bytes)suffix_store.records.push_back(*suffix_bytes);
 RegionHandoffJournal checkpoint_recovery;
 auto suffix_latest_expected=checkpoint_recovery.recover_from_checkpoint(checkpoint,suffix_store);
 auto suffix_latest=suffix_latest_expected?checkpoint_recovery.latest(9002,{7},{10},{20},12):std::nullopt;
 check(suffix_bytes&&suffix_latest_expected&&checkpoint_recovery.next_sequence()==checkpoint.last_global_sequence+2&&
       suffix_latest&&suffix_latest->event==RegionHandoffJournalEvent::Begun,
       "recover checkpoint state and replay contiguous suffix");

 // Once a checkpoint is the recovery base, locked appends must replay that
 // base plus the active suffix rather than incorrectly restarting at sequence 1.
 const auto checkpoint_append_lock_path=std::filesystem::temp_directory_path()/
  ("dwe-handoff-checkpoint-append-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count())+".lock");
 {
  FileRegionHandoffJournalCoordinationLock checkpoint_append_lock(checkpoint_append_lock_path);
  check(checkpoint_append_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire journal lock for checkpoint-based append");
  auto checkpoint_append_record=r;
  checkpoint_append_record.transfer_id=9003;
  const bool checkpoint_append_ok=checkpoint_recovery.append(
      suffix_store,checkpoint_append_record,&checkpoint_append_lock);
  auto checkpoint_appended=checkpoint_recovery.latest(9003,{7},{10},{20},12);
  check(checkpoint_append_ok&&checkpoint_recovery.next_sequence()==checkpoint.last_global_sequence+3&&
        checkpoint_appended&&checkpoint_appended->event==RegionHandoffJournalEvent::Begun&&
        suffix_store.records.size()==2,
        "append after checkpoint recovery using the checkpoint sequence base");
  auto second_checkpoint_append=checkpoint_append_record;
  second_checkpoint_append.transfer_id=9004;
  const bool second_checkpoint_append_ok=checkpoint_recovery.append(
      suffix_store,second_checkpoint_append,&checkpoint_append_lock);
  check(second_checkpoint_append_ok&&checkpoint_recovery.next_sequence()==checkpoint.last_global_sequence+4&&
        suffix_store.records.size()==3,
        "refresh checkpoint plus active suffix before consecutive appends");
 }
 std::error_code checkpoint_append_lock_cleanup_error;
 std::filesystem::remove(checkpoint_append_lock_path,checkpoint_append_lock_cleanup_error);
 check(!checkpoint_append_lock_cleanup_error,"remove checkpoint append lock fixture");
 MemoryStore empty_suffix;
 RegionHandoffJournal checkpoint_only_recovery;
 auto checkpoint_only_ok=checkpoint_only_recovery.recover_from_checkpoint(checkpoint,empty_suffix);
 auto checkpoint_only_latest=checkpoint_only_ok?checkpoint_only_recovery.latest(9001,{7},{10},{20},12):std::nullopt;
 check(checkpoint_only_ok&&checkpoint_only_recovery.next_sequence()==checkpoint.last_global_sequence+1&&
       checkpoint_only_latest&&checkpoint_only_latest->event==RegionHandoffJournalEvent::Activated,
       "recover checkpoint without suffix");
 MemoryStore multi_transfer_suffix;
 auto advance_second_transfer=checkpoint_other;
 advance_second_transfer.sequence=3;
 advance_second_transfer.event=RegionHandoffJournalEvent::SnapshotStaged;
 advance_second_transfer.snapshot_sequence=40;
 const auto advance_second_bytes=RegionHandoffJournalCodec::encode(advance_second_transfer);
 if(advance_second_bytes)multi_transfer_suffix.records.push_back(*advance_second_bytes);
 RegionHandoffJournal multi_transfer_recovery;
 const bool multi_transfer_recovered=multi_transfer_recovery.recover_from_checkpoint(
     two_transfer_checkpoint,multi_transfer_suffix);
 const auto retained_first_transfer=multi_transfer_recovery.latest(9001,{7},{10},{20},12);
 const auto advanced_second_transfer=multi_transfer_recovery.latest(9002,{7},{10},{20},12);
 check(advance_second_bytes&&multi_transfer_recovered&&
       multi_transfer_recovery.next_sequence()==4&&multi_transfer_recovery.transfer_count()==2&&
       retained_first_transfer&&retained_first_transfer->event==RegionHandoffJournalEvent::Begun&&
       advanced_second_transfer&&advanced_second_transfer->event==RegionHandoffJournalEvent::SnapshotStaged&&
       advanced_second_transfer->snapshot_sequence==40,
       "replay suffix for one checkpointed transfer while retaining other transfer state");
 MemoryStore interleaved_suffix;
 auto advance_second_again=checkpoint_other;
 advance_second_again.sequence=3;
 advance_second_again.event=RegionHandoffJournalEvent::SnapshotStaged;
 advance_second_again.snapshot_sequence=40;
 auto advance_first=checkpoint_begin;
 advance_first.sequence=4;
 advance_first.event=RegionHandoffJournalEvent::SnapshotStaged;
 advance_first.snapshot_sequence=41;
 const auto advance_second_again_bytes=RegionHandoffJournalCodec::encode(advance_second_again);
 const auto advance_first_bytes=RegionHandoffJournalCodec::encode(advance_first);
 if(advance_second_again_bytes)interleaved_suffix.records.push_back(*advance_second_again_bytes);
 if(advance_first_bytes)interleaved_suffix.records.push_back(*advance_first_bytes);
 RegionHandoffJournal interleaved_recovery;
 const bool interleaved_recovered=interleaved_recovery.recover_from_checkpoint(
     two_transfer_checkpoint,interleaved_suffix);
 const auto interleaved_first=interleaved_recovery.latest(9001,{7},{10},{20},12);
 const auto interleaved_second=interleaved_recovery.latest(9002,{7},{10},{20},12);
 check(advance_second_again_bytes&&advance_first_bytes&&interleaved_recovered&&
       interleaved_recovery.next_sequence()==5&&interleaved_recovery.transfer_count()==2&&
       interleaved_first&&interleaved_first->event==RegionHandoffJournalEvent::SnapshotStaged&&
       interleaved_first->snapshot_sequence==41&&
       interleaved_second&&interleaved_second->event==RegionHandoffJournalEvent::SnapshotStaged&&
       interleaved_second->snapshot_sequence==40,
       "replay interleaved suffix records across multiple checkpointed transfers");
 MemoryStore repeated_transfer_suffix;
 auto staged_second=checkpoint_other;
 staged_second.sequence=3;
 staged_second.event=RegionHandoffJournalEvent::SnapshotStaged;
 staged_second.snapshot_sequence=40;
 auto freeze_intent_second=staged_second;
 freeze_intent_second.sequence=4;
 freeze_intent_second.event=RegionHandoffJournalEvent::SourceFreezeIntent;
 auto frozen_second=staged_second;
 frozen_second.sequence=5;
 frozen_second.event=RegionHandoffJournalEvent::SourceFrozen;
 const auto staged_second_bytes=RegionHandoffJournalCodec::encode(staged_second);
 const auto freeze_intent_second_bytes=RegionHandoffJournalCodec::encode(freeze_intent_second);
 const auto frozen_second_bytes=RegionHandoffJournalCodec::encode(frozen_second);
 if(staged_second_bytes)repeated_transfer_suffix.records.push_back(*staged_second_bytes);
 if(freeze_intent_second_bytes)repeated_transfer_suffix.records.push_back(*freeze_intent_second_bytes);
 if(frozen_second_bytes)repeated_transfer_suffix.records.push_back(*frozen_second_bytes);
 RegionHandoffJournal repeated_transfer_recovery;
 const bool repeated_transfer_recovered=repeated_transfer_recovery.recover_from_checkpoint(
     two_transfer_checkpoint,repeated_transfer_suffix);
 const auto repeated_first=repeated_transfer_recovery.latest(9001,{7},{10},{20},12);
 const auto repeated_second=repeated_transfer_recovery.latest(9002,{7},{10},{20},12);
 check(staged_second_bytes&&freeze_intent_second_bytes&&frozen_second_bytes&&
       repeated_transfer_recovered&&repeated_transfer_recovery.next_sequence()==6&&
       repeated_transfer_recovery.transfer_count()==2&&
       repeated_first&&repeated_first->event==RegionHandoffJournalEvent::Begun&&
       repeated_second&&repeated_second->event==RegionHandoffJournalEvent::SourceFrozen&&
       repeated_second->snapshot_sequence==40,
       "replay multiple successive milestones for one checkpointed transfer");

 MemoryStore committed_suffix;
 if(staged_second_bytes)committed_suffix.records.push_back(*staged_second_bytes);
 if(freeze_intent_second_bytes)committed_suffix.records.push_back(*freeze_intent_second_bytes);
 if(frozen_second_bytes)committed_suffix.records.push_back(*frozen_second_bytes);
 auto sealed_second=frozen_second;
 sealed_second.sequence=6;
 sealed_second.event=RegionHandoffJournalEvent::FinalDeltaSealed;
 sealed_second.final_delta_sequence=44;
 auto commit_intent_second=sealed_second;
 commit_intent_second.sequence=7;
 commit_intent_second.event=RegionHandoffJournalEvent::AuthorityCommitIntent;
 auto authority_committed_second=commit_intent_second;
 authority_committed_second.sequence=8;
 authority_committed_second.event=RegionHandoffJournalEvent::AuthorityCommitted;
 auto activation_intent_second=authority_committed_second;
 activation_intent_second.sequence=9;
 activation_intent_second.event=RegionHandoffJournalEvent::ActivationIntent;
 auto activated_second=activation_intent_second;
 activated_second.sequence=10;
 activated_second.event=RegionHandoffJournalEvent::Activated;
 const auto sealed_second_bytes=RegionHandoffJournalCodec::encode(sealed_second);
 const auto commit_intent_second_bytes=RegionHandoffJournalCodec::encode(commit_intent_second);
 const auto authority_committed_second_bytes=RegionHandoffJournalCodec::encode(authority_committed_second);
 const auto activation_intent_second_bytes=RegionHandoffJournalCodec::encode(activation_intent_second);
 const auto activated_second_bytes=RegionHandoffJournalCodec::encode(activated_second);
 if(sealed_second_bytes)committed_suffix.records.push_back(*sealed_second_bytes);
 if(commit_intent_second_bytes)committed_suffix.records.push_back(*commit_intent_second_bytes);
 if(authority_committed_second_bytes)committed_suffix.records.push_back(*authority_committed_second_bytes);
 if(activation_intent_second_bytes)committed_suffix.records.push_back(*activation_intent_second_bytes);
 if(activated_second_bytes)committed_suffix.records.push_back(*activated_second_bytes);
 RegionHandoffJournal committed_suffix_recovery;
 const bool committed_suffix_recovered=committed_suffix_recovery.recover_from_checkpoint(
     two_transfer_checkpoint,committed_suffix);
 const auto committed_suffix_first=committed_suffix_recovery.latest(9001,{7},{10},{20},12);
 const auto committed_suffix_second=committed_suffix_recovery.latest(9002,{7},{10},{20},12);
 check(sealed_second_bytes&&commit_intent_second_bytes&&authority_committed_second_bytes&&
       activation_intent_second_bytes&&activated_second_bytes&&
       committed_suffix_recovered&&committed_suffix_recovery.next_sequence()==11&&
       committed_suffix_recovery.transfer_count()==2&&
       committed_suffix_first&&committed_suffix_first->event==RegionHandoffJournalEvent::Begun&&
       committed_suffix_second&&committed_suffix_second->event==RegionHandoffJournalEvent::Activated&&
       committed_suffix_second->snapshot_sequence==40&&
       committed_suffix_second->final_delta_sequence==44,
       "replay authority commit and activation milestones from checkpoint suffix");

 // Once the authority commit records a final-delta sequence, recovery must
 // reject a later legal activation event that attempts to rewrite that sequence.
 auto committed_checkpoint=two_transfer_checkpoint;
 committed_checkpoint.latest_records[1].event=RegionHandoffJournalEvent::AuthorityCommitted;
 committed_checkpoint.latest_records[1].snapshot_sequence=40;
 committed_checkpoint.latest_records[1].final_delta_sequence=44;
 auto rewritten_delta=committed_checkpoint.latest_records[1];
 rewritten_delta.sequence=3;
 rewritten_delta.event=RegionHandoffJournalEvent::ActivationIntent;
 rewritten_delta.final_delta_sequence=45;
 MemoryStore rewritten_delta_suffix;
 const auto rewritten_delta_bytes=RegionHandoffJournalCodec::encode(rewritten_delta);
 if(rewritten_delta_bytes)rewritten_delta_suffix.records.push_back(*rewritten_delta_bytes);
 RegionHandoffJournal rewritten_delta_recovery;
 check(rewritten_delta_bytes&&
       !rewritten_delta_recovery.recover_from_checkpoint(committed_checkpoint,rewritten_delta_suffix)&&
       rewritten_delta_recovery.recovery_required()&&
       rewritten_delta_recovery.transfer_count()==0,
       "reject final-delta sequence mutation after authority commit during suffix recovery");

 // A snapshot sequence is immutable once staged. A later legal final-delta
 // seal must not be able to rewrite the snapshot while replaying a suffix.
 auto frozen_checkpoint=two_transfer_checkpoint;
 frozen_checkpoint.latest_records[1].event=RegionHandoffJournalEvent::SourceFrozen;
 frozen_checkpoint.latest_records[1].snapshot_sequence=40;
 auto rewritten_snapshot=frozen_checkpoint.latest_records[1];
 rewritten_snapshot.sequence=3;
 rewritten_snapshot.event=RegionHandoffJournalEvent::FinalDeltaSealed;
 rewritten_snapshot.snapshot_sequence=41;
 rewritten_snapshot.final_delta_sequence=44;
 MemoryStore rewritten_snapshot_suffix;
 const auto rewritten_snapshot_bytes=RegionHandoffJournalCodec::encode(rewritten_snapshot);
 if(rewritten_snapshot_bytes)rewritten_snapshot_suffix.records.push_back(*rewritten_snapshot_bytes);
 RegionHandoffJournal rewritten_snapshot_recovery;
 check(rewritten_snapshot_bytes&&
       !rewritten_snapshot_recovery.recover_from_checkpoint(frozen_checkpoint,rewritten_snapshot_suffix)&&
       rewritten_snapshot_recovery.recovery_required()&&
       rewritten_snapshot_recovery.transfer_count()==0,
       "reject snapshot sequence mutation during final-delta suffix recovery");

 // Activated is terminal: a later journal event must not resurrect the transfer.
 auto activated_checkpoint=checkpoint;
 auto resurrected_transfer=activated_checkpoint.latest_records.front();
 resurrected_transfer.sequence=activated_checkpoint.last_global_sequence+1;
 resurrected_transfer.event=RegionHandoffJournalEvent::ActivationIntent;
 MemoryStore resurrection_suffix;
 const auto resurrected_transfer_bytes=RegionHandoffJournalCodec::encode(resurrected_transfer);
 if(resurrected_transfer_bytes)resurrection_suffix.records.push_back(*resurrected_transfer_bytes);
 RegionHandoffJournal resurrection_recovery;
 check(resurrected_transfer_bytes&&
       !resurrection_recovery.recover_from_checkpoint(activated_checkpoint,resurrection_suffix)&&
       resurrection_recovery.recovery_required()&&
       resurrection_recovery.transfer_count()==0,
       "reject suffix events after terminal activated checkpoint state");

 // Aborted and reconciliation-required records are terminal tombstones too.
 // A suffix must not revive either transfer after checkpoint recovery.
 auto aborted_checkpoint=two_transfer_checkpoint;
 aborted_checkpoint.latest_records[0].event=RegionHandoffJournalEvent::Aborted;
 auto aborted_followup=aborted_checkpoint.latest_records[0];
 aborted_followup.sequence=aborted_checkpoint.last_global_sequence+1;
 aborted_followup.event=RegionHandoffJournalEvent::SnapshotStaged;
 aborted_followup.snapshot_sequence=40;
 MemoryStore aborted_suffix;
 const auto aborted_followup_bytes=RegionHandoffJournalCodec::encode(aborted_followup);
 if(aborted_followup_bytes)aborted_suffix.records.push_back(*aborted_followup_bytes);
 RegionHandoffJournal aborted_recovery;
 check(aborted_followup_bytes&&
       !aborted_recovery.recover_from_checkpoint(aborted_checkpoint,aborted_suffix)&&
       aborted_recovery.recovery_required()&&aborted_recovery.transfer_count()==0,
       "reject suffix events after terminal aborted checkpoint state");

 auto reconciliation_checkpoint=two_transfer_checkpoint;
 reconciliation_checkpoint.latest_records[0].event=RegionHandoffJournalEvent::ReconciliationRequired;
 auto reconciliation_followup=reconciliation_checkpoint.latest_records[0];
 reconciliation_followup.sequence=reconciliation_checkpoint.last_global_sequence+1;
 reconciliation_followup.event=RegionHandoffJournalEvent::SnapshotStaged;
 reconciliation_followup.snapshot_sequence=40;
 MemoryStore reconciliation_suffix;
 const auto reconciliation_followup_bytes=RegionHandoffJournalCodec::encode(reconciliation_followup);
 if(reconciliation_followup_bytes)reconciliation_suffix.records.push_back(*reconciliation_followup_bytes);
 RegionHandoffJournal reconciliation_recovery;
 check(reconciliation_followup_bytes&&
       !reconciliation_recovery.recover_from_checkpoint(reconciliation_checkpoint,reconciliation_suffix)&&
       reconciliation_recovery.recovery_required()&&reconciliation_recovery.transfer_count()==0,
       "reject suffix events after terminal reconciliation-required checkpoint state");

 // A terminal tombstone also reserves its immutable transfer identity.
 // Reusing the ID with a different region must be diagnosed as identity conflict.
 auto aborted_identity_checkpoint=two_transfer_checkpoint;
 aborted_identity_checkpoint.latest_records[0].event=RegionHandoffJournalEvent::Aborted;
 auto reused_aborted_identity=aborted_identity_checkpoint.latest_records[0];
 reused_aborted_identity.sequence=aborted_identity_checkpoint.last_global_sequence+1;
 reused_aborted_identity.region={99};
 reused_aborted_identity.event=RegionHandoffJournalEvent::SnapshotStaged;
 reused_aborted_identity.snapshot_sequence=40;
 MemoryStore aborted_identity_suffix;
 const auto reused_aborted_identity_bytes=RegionHandoffJournalCodec::encode(reused_aborted_identity);
 if(reused_aborted_identity_bytes)aborted_identity_suffix.records.push_back(*reused_aborted_identity_bytes);
 RegionHandoffJournal aborted_identity_recovery;
 check(reused_aborted_identity_bytes&&
       !aborted_identity_recovery.recover_from_checkpoint(aborted_identity_checkpoint,aborted_identity_suffix)&&
       aborted_identity_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::TransferIdentityConflict&&
       aborted_identity_recovery.recovery_required()&&aborted_identity_recovery.transfer_count()==0,
       "retain immutable transfer identity after aborted checkpoint tombstone");

 // An in-flight AbortIntent also reserves the complete immutable identity.
 // A later suffix record must not rebind the transfer while resolving the abort.
 auto abort_identity_checkpoint=aborted_identity_checkpoint;
 abort_identity_checkpoint.latest_records[0].event=RegionHandoffJournalEvent::AbortIntent;
 abort_identity_checkpoint.latest_records[0].snapshot_sequence=40;
 auto check_abort_intent_identity=[&](RegionHandoffJournalRecord changed,const char* message){
  MemoryStore suffix;
  changed.sequence=abort_identity_checkpoint.last_global_sequence+1;
  changed.event=RegionHandoffJournalEvent::Aborted;
  changed.snapshot_sequence=40;
  const auto bytes=RegionHandoffJournalCodec::encode(changed);
  if(bytes)suffix.records.push_back(*bytes);
  RegionHandoffJournal recovery;
  check(bytes&&!recovery.recover_from_checkpoint(abort_identity_checkpoint,suffix)&&
        recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::TransferIdentityConflict&&
        recovery.recovery_required()&&recovery.transfer_count()==0,message);
 };
 auto changed_abort_region=abort_identity_checkpoint.latest_records[0];
 changed_abort_region.region={99};
 check_abort_intent_identity(changed_abort_region,
       "retain abort-intent region identity during suffix resolution");
 auto changed_abort_source=abort_identity_checkpoint.latest_records[0];
 changed_abort_source.source={11};
 check_abort_intent_identity(changed_abort_source,
       "retain abort-intent source identity during suffix resolution");
 auto changed_abort_target=abort_identity_checkpoint.latest_records[0];
 changed_abort_target.target={21};
 check_abort_intent_identity(changed_abort_target,
       "retain abort-intent target identity during suffix resolution");
 auto changed_abort_epoch=abort_identity_checkpoint.latest_records[0];
 changed_abort_epoch.source_epoch=13;
 check_abort_intent_identity(changed_abort_epoch,
       "retain abort-intent source epoch during suffix resolution");

 // The transfer identity tuple also includes source, target, and source epoch.
 // Each component remains reserved by an aborted checkpoint tombstone.
 auto check_aborted_identity_component=[&](RegionHandoffJournalRecord changed,const char* message){
  MemoryStore suffix;
  changed.sequence=aborted_identity_checkpoint.last_global_sequence+1;
  changed.event=RegionHandoffJournalEvent::SnapshotStaged;
  changed.snapshot_sequence=40;
  const auto bytes=RegionHandoffJournalCodec::encode(changed);
  if(bytes)suffix.records.push_back(*bytes);
  RegionHandoffJournal recovery;
  check(bytes&&!recovery.recover_from_checkpoint(aborted_identity_checkpoint,suffix)&&
        recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::TransferIdentityConflict&&
        recovery.recovery_required()&&recovery.transfer_count()==0,message);
 };
 auto changed_source=reused_aborted_identity;
 changed_source.region=aborted_identity_checkpoint.latest_records[0].region;
 changed_source.source={11};
 check_aborted_identity_component(changed_source,
       "retain aborted transfer source identity across checkpoint recovery");
 auto changed_target=reused_aborted_identity;
 changed_target.region=aborted_identity_checkpoint.latest_records[0].region;
 changed_target.target={21};
 check_aborted_identity_component(changed_target,
       "retain aborted transfer target identity across checkpoint recovery");
 auto changed_epoch=reused_aborted_identity;
 changed_epoch.region=aborted_identity_checkpoint.latest_records[0].region;
 changed_epoch.source_epoch=13;
 check_aborted_identity_component(changed_epoch,
       "retain aborted transfer source epoch across checkpoint recovery");

 MemoryStore bad_suffix;
 auto bad_suffix_record=active;bad_suffix_record.sequence=checkpoint.last_global_sequence+2;
 auto bad_suffix_bytes=RegionHandoffJournalCodec::encode(bad_suffix_record);
 if(bad_suffix_bytes)bad_suffix.records.push_back(*bad_suffix_bytes);
 RegionHandoffJournal bad_suffix_recovery;
 check(!bad_suffix_recovery.recover_from_checkpoint(checkpoint,bad_suffix)&&
       bad_suffix_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::SequenceDiscontinuity&&
       bad_suffix_recovery.recovery_required()&&bad_suffix_recovery.transfer_count()==0,
       "reject non-contiguous checkpoint suffix without exposing partial state");
 MemoryStore identity_suffix;
 auto reused_suffix=r;reused_suffix.sequence=checkpoint.last_global_sequence+1;reused_suffix.region={99};
 auto reused_suffix_bytes=RegionHandoffJournalCodec::encode(reused_suffix);
 if(reused_suffix_bytes)identity_suffix.records.push_back(*reused_suffix_bytes);
 RegionHandoffJournal identity_suffix_recovery;
 check(!identity_suffix_recovery.recover_from_checkpoint(checkpoint,identity_suffix)&&
       identity_suffix_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::TransferIdentityConflict,
       "checkpoint preserves transfer ID tombstones across suffix replay");
 auto invalid_checkpoint_for_recovery=checkpoint;invalid_checkpoint_for_recovery.generation=0;
 RegionHandoffJournal invalid_checkpoint_recovery;
 check(!invalid_checkpoint_recovery.recover_from_checkpoint(invalid_checkpoint_for_recovery,empty_suffix)&&
       invalid_checkpoint_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::InvalidCheckpoint,
       "reject invalid checkpoint before reading suffix");

 // A valid first suffix record must not leak checkpoint or replayed state
 // when a later record breaks the transfer progression.
 auto staged_before_failure=checkpoint_begin;
 staged_before_failure.sequence=3;
 staged_before_failure.event=RegionHandoffJournalEvent::SnapshotStaged;
 staged_before_failure.snapshot_sequence=40;
 auto invalid_after_staged=staged_before_failure;
 invalid_after_staged.sequence=4;
 invalid_after_staged.event=RegionHandoffJournalEvent::Activated;
 invalid_after_staged.final_delta_sequence=44;
 MemoryStore late_invalid_suffix;
 const auto staged_before_failure_bytes=RegionHandoffJournalCodec::encode(staged_before_failure);
 const auto invalid_after_staged_bytes=RegionHandoffJournalCodec::encode(invalid_after_staged);
 if(staged_before_failure_bytes)late_invalid_suffix.records.push_back(*staged_before_failure_bytes);
 if(invalid_after_staged_bytes)late_invalid_suffix.records.push_back(*invalid_after_staged_bytes);
 RegionHandoffJournal late_invalid_recovery;
 check(staged_before_failure_bytes&&invalid_after_staged_bytes&&
       !late_invalid_recovery.recover_from_checkpoint(two_transfer_checkpoint,late_invalid_suffix)&&
       late_invalid_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::InvalidProgression&&
       late_invalid_recovery.failed_record_index()==2&&late_invalid_recovery.failed_sequence()==4&&
       late_invalid_recovery.recovery_required()&&late_invalid_recovery.transfer_count()==0&&
       late_invalid_recovery.next_sequence()==1,
       "discard checkpoint and valid suffix prefix when later suffix progression is invalid");

 // A malformed later suffix record must report its exact position without
 // exposing the checkpoint or an earlier successfully decoded suffix record.
 MemoryStore corrupt_late_suffix;
 if(staged_before_failure_bytes)corrupt_late_suffix.records.push_back(*staged_before_failure_bytes);
 corrupt_late_suffix.records.push_back(std::vector<std::uint8_t>{0x44,0x57,0x48});
 RegionHandoffJournal corrupt_late_recovery;
 check(staged_before_failure_bytes&&
       !corrupt_late_recovery.recover_from_checkpoint(two_transfer_checkpoint,corrupt_late_suffix)&&
       corrupt_late_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::CorruptRecord&&
       corrupt_late_recovery.failed_record_index()==2&&corrupt_late_recovery.failed_sequence()==0&&
       corrupt_late_recovery.recovery_required()&&corrupt_late_recovery.transfer_count()==0&&
       corrupt_late_recovery.next_sequence()==1,
       "discard checkpoint and valid suffix prefix when a later suffix record is corrupt");

 // A later suffix record with a sequence gap must not expose the valid prefix.
 auto gapped_after_staged=staged_before_failure;
 gapped_after_staged.sequence=5;
 gapped_after_staged.event=RegionHandoffJournalEvent::SourceFreezeIntent;
 MemoryStore gapped_late_suffix;
 const auto gapped_after_staged_bytes=RegionHandoffJournalCodec::encode(gapped_after_staged);
 if(staged_before_failure_bytes&&gapped_after_staged_bytes)
  gapped_late_suffix.records={*staged_before_failure_bytes,*gapped_after_staged_bytes};
 RegionHandoffJournal gapped_late_recovery;
 check(staged_before_failure_bytes&&gapped_after_staged_bytes&&
       !gapped_late_recovery.recover_from_checkpoint(two_transfer_checkpoint,gapped_late_suffix)&&
       gapped_late_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::SequenceDiscontinuity&&
       gapped_late_recovery.failed_record_index()==2&&gapped_late_recovery.failed_sequence()==5&&
       gapped_late_recovery.recovery_required()&&gapped_late_recovery.transfer_count()==0&&
       gapped_late_recovery.next_sequence()==1,
       "discard checkpoint and valid suffix prefix when a later suffix sequence is discontinuous");

 // UINT64_MAX is not a recoverable suffix sequence: accepting it would
 // leave no representable next_sequence value and would permit wraparound.
 auto final_sequence_checkpoint=checkpoint_begin;
 final_sequence_checkpoint.sequence=std::numeric_limits<std::uint64_t>::max()-1;
 RegionHandoffJournalCheckpoint final_sequence_base{
     81,std::numeric_limits<std::uint64_t>::max()-1,{final_sequence_checkpoint}};
 auto exhausted_suffix_record=checkpoint_begin;
 exhausted_suffix_record.sequence=std::numeric_limits<std::uint64_t>::max();
 exhausted_suffix_record.event=RegionHandoffJournalEvent::SnapshotStaged;
 exhausted_suffix_record.snapshot_sequence=40;
 MemoryStore exhausted_checkpoint_suffix;
 const auto exhausted_suffix_bytes=RegionHandoffJournalCodec::encode(exhausted_suffix_record);
 if(exhausted_suffix_bytes)exhausted_checkpoint_suffix.records.push_back(*exhausted_suffix_bytes);
 RegionHandoffJournal exhausted_suffix_recovery;
 check(exhausted_suffix_bytes&&
       RegionHandoffJournalCheckpointCodec::encode(final_sequence_base).has_value()&&
       !exhausted_suffix_recovery.recover_from_checkpoint(final_sequence_base,exhausted_checkpoint_suffix)&&
       exhausted_suffix_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::SequenceDiscontinuity&&
       exhausted_suffix_recovery.failed_record_index()==1&&
       exhausted_suffix_recovery.failed_sequence()==std::numeric_limits<std::uint64_t>::max()&&
       exhausted_suffix_recovery.recovery_required()&&
       exhausted_suffix_recovery.transfer_count()==0&&
       exhausted_suffix_recovery.next_sequence()==1,
       "reject exhausted UINT64_MAX checkpoint suffix sequence without exposing partial state");

 // A suffix-store read failure after a previously successful recovery must
 // discard the old live state rather than leave it visible as trusted state.
 MemoryStore seeded_state_store;
 const auto seeded_state_bytes=RegionHandoffJournalCodec::encode(checkpoint_begin);
 if(seeded_state_bytes)seeded_state_store.records.push_back(*seeded_state_bytes);
 RegionHandoffJournal failed_suffix_read_recovery;
 const bool seeded_state_ok=seeded_state_bytes&&failed_suffix_read_recovery.recover(seeded_state_store)&&
     failed_suffix_read_recovery.transfer_count()==1;
 MemoryStore unreadable_suffix_store;
 unreadable_suffix_store.read_ok=false;
 check(seeded_state_ok&&
       !failed_suffix_read_recovery.recover_from_checkpoint(checkpoint,unreadable_suffix_store)&&
       failed_suffix_read_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::StoreReadFailed&&
       failed_suffix_read_recovery.recovery_required()&&
       failed_suffix_read_recovery.transfer_count()==0&&
       failed_suffix_read_recovery.next_sequence()==1&&
       unreadable_suffix_store.read_calls==1,
       "clear prior live state when checkpoint suffix storage cannot be read");

 // Duplicate transfer IDs with conflicting identities inside the checkpoint
 // are invalid before any suffix-store read is attempted.
 auto conflicting_checkpoint_identity=two_transfer_checkpoint;
 conflicting_checkpoint_identity.latest_records[1].transfer_id=
     conflicting_checkpoint_identity.latest_records[0].transfer_id;
 conflicting_checkpoint_identity.latest_records[1].region={99};
 MemoryStore unread_suffix;
 RegionHandoffJournal conflicting_checkpoint_recovery;
 check(!conflicting_checkpoint_recovery.recover_from_checkpoint(
         conflicting_checkpoint_identity,unread_suffix)&&
       conflicting_checkpoint_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::InvalidCheckpoint&&
       unread_suffix.read_calls==0&&conflicting_checkpoint_recovery.recovery_required()&&
       conflicting_checkpoint_recovery.transfer_count()==0,
       "reject conflicting transfer identity within checkpoint before suffix read");

 auto duplicate_checkpoint_entry=two_transfer_checkpoint;
 duplicate_checkpoint_entry.latest_records[1]=duplicate_checkpoint_entry.latest_records[0];
 duplicate_checkpoint_entry.latest_records[1].sequence=2;
 MemoryStore duplicate_unread_suffix;
 RegionHandoffJournal duplicate_checkpoint_recovery;
 check(!duplicate_checkpoint_recovery.recover_from_checkpoint(
         duplicate_checkpoint_entry,duplicate_unread_suffix)&&
       duplicate_checkpoint_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::InvalidCheckpoint&&
       duplicate_unread_suffix.read_calls==0&&duplicate_checkpoint_recovery.recovery_required()&&
       duplicate_checkpoint_recovery.transfer_count()==0,
       "reject duplicate same-identity transfer entries within checkpoint before suffix read");


 // Exercise the file-backed adapter across reopen and preserve a torn tail for
 // the journal codec to reject instead of silently accepting a truncated history.
 const auto journal_path = std::filesystem::temp_directory_path() /
     ("dwe-handoff-journal-" + std::to_string(
         std::chrono::steady_clock::now().time_since_epoch().count())) / "handoff.log";
 {
  FileRegionHandoffJournalStore file_store(journal_path);
  FileRegionHandoffJournalCoordinationLock file_lock(journal_path.parent_path()/"journal.lock");
  check(file_lock.lock()==FileRegionHandoffJournalLockResult::Acquired&&file_lock.owns_lock(),
        "file journal coordination lock acquired before append");
  auto direct_append_record=r;direct_append_record.sequence=1;
  auto encoded_begin=RegionHandoffJournalCodec::encode(direct_append_record);
  check(encoded_begin&&file_store.append_and_flush(*encoded_begin)==RegionHandoffJournalAppendResult::LockNotHeld,
        "file journal store rejects append without journal-wide coordination lock");
  RegionHandoffJournal file_writer;
  check(!file_writer.append(file_store,r)&&file_writer.next_sequence()==1&&file_writer.transfer_count()==0,
        "journal append rejects missing coordination lock without advancing state");
  check(file_writer.append(file_store,r,&file_lock),"file journal durably appends begin record while coordinated");
  auto staged=r;staged.event=RegionHandoffJournalEvent::SnapshotStaged;staged.snapshot_sequence=40;
  check(file_writer.append(file_store,staged,&file_lock),"file journal durably appends next milestone while coordinated");
 }
 {
  FileRegionHandoffJournalStore reopened(journal_path);
  RegionHandoffJournal file_recovery;
  auto restored=file_recovery.recover(reopened);
  auto file_latest=file_recovery.latest(9001,{7},{10},{20},12);
  check(restored&&file_recovery.next_sequence()==3&&file_latest&&
        file_latest->event==RegionHandoffJournalEvent::SnapshotStaged,
        "file journal restores ordered milestones after reopen");
  std::ofstream tail(journal_path,std::ios::binary|std::ios::app);
  const char torn[]={char(0x44),char(0x57),char(0x48)};
  tail.write(torn,sizeof(torn));
 }
 {
  FileRegionHandoffJournalStore reopened(journal_path);
  RegionHandoffJournal damaged_file_recovery;
  check(!damaged_file_recovery.recover(reopened)&&
        damaged_file_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::CorruptRecord&&
        damaged_file_recovery.failed_record_index()==3&&
        damaged_file_recovery.failed_sequence()==0,
        "file journal exposes torn tail as corrupt with no trusted sequence");
 }
 std::error_code journal_cleanup_error;
 std::filesystem::remove_all(journal_path.parent_path(),journal_cleanup_error);
 check(!journal_cleanup_error,"remove file journal test directory");



 // DWHL v1 segment codec and immutable generation store bind a suffix to its checkpoint base.
 RegionHandoffJournalLogSegment segment;
 segment.generation=11;
 segment.base_sequence=checkpoint.last_global_sequence;
 auto segment_record=r;
 segment_record.sequence=segment.base_sequence+1;
 segment_record.transfer_id=9002;
 segment_record.event=RegionHandoffJournalEvent::Begun;
 segment.records.push_back(segment_record);
 // Active append encoding accepts only the exact next durable sequence.
 auto next_record_bytes=RegionHandoffJournalLogSegmentCodec::encode_next_record(
     segment_record,segment.base_sequence+1);
 auto wrong_sequence_record=segment_record;
 ++wrong_sequence_record.sequence;
 check(next_record_bytes&&
       RegionHandoffJournalCodec::decode(*next_record_bytes,segment_record)&&
       !RegionHandoffJournalLogSegmentCodec::encode_next_record(
           wrong_sequence_record,segment.base_sequence+1)&&
       !RegionHandoffJournalLogSegmentCodec::encode_next_record(
           segment_record,std::numeric_limits<std::uint64_t>::max()),
       "encode only the exact next non-exhausting active segment record");
 // An active writer persists the DWHL header once, then appends records.
 const auto active_header=RegionHandoffJournalLogSegmentCodec::encode_header(
     segment.generation,segment.base_sequence);
 std::uint64_t active_generation=999,active_base=999;
 check(active_header&&active_header->size()==RegionHandoffJournalLogSegmentCodec::header_size()&&
       RegionHandoffJournalLogSegmentCodec::decode_header(*active_header,active_generation,active_base)&&
       active_generation==segment.generation&&active_base==segment.base_sequence,
       "round-trip standalone active handoff segment header");
 auto damaged_active_header=active_header.value_or(std::vector<std::uint8_t>{});
 if(!damaged_active_header.empty()) damaged_active_header[24]^=1;
 active_generation=999;active_base=999;
 check(!RegionHandoffJournalLogSegmentCodec::decode_header(
           damaged_active_header,active_generation,active_base)&&
       active_generation==999&&active_base==999,
       "reject damaged active segment header without modifying decoded identity");
 check(!RegionHandoffJournalLogSegmentCodec::encode_header(
           0,segment.base_sequence)&&
       !RegionHandoffJournalLogSegmentCodec::encode_header(
           segment.generation,std::numeric_limits<std::uint64_t>::max()),
       "reject invalid active segment header identity");
 auto segment_bytes=RegionHandoffJournalLogSegmentCodec::encode(segment);
 RegionHandoffJournalLogSegment segment_decoded;
 check(segment_bytes&&RegionHandoffJournalLogSegmentCodec::decode(*segment_bytes,segment_decoded)&&
       segment_decoded.generation==segment.generation&&
       segment_decoded.base_sequence==segment.base_sequence&&
       segment_decoded.records.size()==1&&
       segment_decoded.records.front().sequence==segment.base_sequence+1,
       "round-trip versioned handoff journal log segment");
 // A generation may contain no suffix records when the checkpoint already
 // covers the complete journal. The empty DWHL payload is still a valid image.
 const RegionHandoffJournalLogSegment empty_segment{segment.generation+1,segment.base_sequence,{}};
 const auto empty_segment_bytes=RegionHandoffJournalLogSegmentCodec::encode(empty_segment);
 RegionHandoffJournalLogSegment empty_segment_decoded{999,999,{r}};
 check(empty_segment_bytes&&
       RegionHandoffJournalLogSegmentCodec::decode(*empty_segment_bytes,empty_segment_decoded)&&
       empty_segment_decoded.generation==empty_segment.generation&&
       empty_segment_decoded.base_sequence==empty_segment.base_sequence&&
       empty_segment_decoded.records.empty(),
       "round-trip valid empty handoff journal log segment");
 // The final representable non-exhausted journal sequence is UINT64_MAX - 1.
 // A one-record suffix ending there must remain valid; only a record at
 // UINT64_MAX would exhaust the sequence space and be rejected.
 auto boundary_segment=segment;
 boundary_segment.generation=segment.generation+2;
 boundary_segment.base_sequence=std::numeric_limits<std::uint64_t>::max()-2;
 boundary_segment.records.front().sequence=std::numeric_limits<std::uint64_t>::max()-1;
 const auto boundary_segment_bytes=RegionHandoffJournalLogSegmentCodec::encode(boundary_segment);
 RegionHandoffJournalLogSegment boundary_segment_decoded;
 check(boundary_segment_bytes&&
       RegionHandoffJournalLogSegmentCodec::decode(*boundary_segment_bytes,boundary_segment_decoded)&&
       boundary_segment_decoded.generation==boundary_segment.generation&&
       boundary_segment_decoded.base_sequence==boundary_segment.base_sequence&&
       boundary_segment_decoded.records.size()==1&&
       boundary_segment_decoded.records.front().sequence==std::numeric_limits<std::uint64_t>::max()-1,
       "round-trip log segment ending at UINT64_MAX - 1");
 auto trailing_garbage_segment=empty_segment_bytes.value_or(std::vector<std::uint8_t>{});
 trailing_garbage_segment.push_back(0xA5);
 const RegionHandoffJournalLogSegment preserved_empty_segment{777,778,{r}};
 auto trailing_garbage_output=preserved_empty_segment;
 check(!RegionHandoffJournalLogSegmentCodec::decode(trailing_garbage_segment,trailing_garbage_output)&&
       RegionHandoffJournalLogSegmentCodec::encode(trailing_garbage_output)==
           RegionHandoffJournalLogSegmentCodec::encode(preserved_empty_segment),
       "reject trailing non-record bytes without modifying caller log segment output");
 auto corrupt_segment=segment_bytes.value_or(std::vector<std::uint8_t>{});
 if(!corrupt_segment.empty()) corrupt_segment.back()^=1;
 const RegionHandoffJournalLogSegment unchanged_segment{901,902,{r}};
 auto preserved_segment=unchanged_segment;
 check(!RegionHandoffJournalLogSegmentCodec::decode(corrupt_segment,preserved_segment)&&
       RegionHandoffJournalLogSegmentCodec::encode(preserved_segment)==
           RegionHandoffJournalLogSegmentCodec::encode(unchanged_segment),
       "preserve caller log segment output when checksum validation fails");
 auto damaged_header_checksum=segment_bytes.value_or(std::vector<std::uint8_t>{});
 if(damaged_header_checksum.size()>=RegionHandoffJournalLogSegmentCodec::header_size())
   damaged_header_checksum[24]^=1;
 check(!RegionHandoffJournalLogSegmentCodec::decode(damaged_header_checksum,preserved_segment)&&
       RegionHandoffJournalLogSegmentCodec::encode(preserved_segment)==
           RegionHandoffJournalLogSegmentCodec::encode(unchanged_segment),
       "preserve caller log segment output when header checksum validation fails");
 auto damaged_embedded_record_checksum=segment_bytes.value_or(std::vector<std::uint8_t>{});
 if(damaged_embedded_record_checksum.size()>=RegionHandoffJournalLogSegmentCodec::header_size()+8)
   damaged_embedded_record_checksum.back()^=1;
 check(!RegionHandoffJournalLogSegmentCodec::decode(damaged_embedded_record_checksum,preserved_segment)&&
       RegionHandoffJournalLogSegmentCodec::encode(preserved_segment)==
           RegionHandoffJournalLogSegmentCodec::encode(unchanged_segment),
       "preserve caller log segment output when embedded record checksum validation fails");
 auto truncated_segment=segment_bytes.value_or(std::vector<std::uint8_t>{});
 if(!truncated_segment.empty()) truncated_segment.pop_back();
 check(!RegionHandoffJournalLogSegmentCodec::decode(truncated_segment,preserved_segment)&&
       RegionHandoffJournalLogSegmentCodec::encode(preserved_segment)==
           RegionHandoffJournalLogSegmentCodec::encode(unchanged_segment),
       "preserve caller log segment output when final record is truncated");
 truncated_segment=segment_bytes.value_or(std::vector<std::uint8_t>{});
 if(truncated_segment.size()>RegionHandoffJournalLogSegmentCodec::header_size())
   truncated_segment.resize(RegionHandoffJournalLogSegmentCodec::header_size()-1);
 check(!RegionHandoffJournalLogSegmentCodec::decode(truncated_segment,preserved_segment)&&
       RegionHandoffJournalLogSegmentCodec::encode(preserved_segment)==
           RegionHandoffJournalLogSegmentCodec::encode(unchanged_segment),
       "preserve caller log segment output when header is truncated");
 auto unsupported_segment=segment_bytes.value_or(std::vector<std::uint8_t>{});
 if(unsupported_segment.size()>=RegionHandoffJournalLogSegmentCodec::header_size()){
   unsupported_segment[7]=2;
   const auto header_checksum=region_handoff_journal_detail::checksum(
       std::span<const std::uint8_t>(unsupported_segment.data(),24));
   for(int i=0;i<8;++i)unsupported_segment[24+static_cast<std::size_t>(i)]=
       static_cast<std::uint8_t>(header_checksum>>(56-8*i));
 }
 check(!RegionHandoffJournalLogSegmentCodec::decode(unsupported_segment,preserved_segment)&&
       RegionHandoffJournalLogSegmentCodec::encode(preserved_segment)==
           RegionHandoffJournalLogSegmentCodec::encode(unchanged_segment),
       "preserve caller log segment output when version validation fails");
 auto malformed_segment=segment_bytes.value_or(std::vector<std::uint8_t>{});
 if(malformed_segment.size()>=RegionHandoffJournalLogSegmentCodec::header_size()){
   malformed_segment[0]^=1;
   const auto magic_checksum=region_handoff_journal_detail::checksum(
       std::span<const std::uint8_t>(malformed_segment.data(),24));
   for(int i=0;i<8;++i)malformed_segment[24+static_cast<std::size_t>(i)]=
       static_cast<std::uint8_t>(magic_checksum>>(56-8*i));
 }
 check(!RegionHandoffJournalLogSegmentCodec::decode(malformed_segment,preserved_segment)&&
       RegionHandoffJournalLogSegmentCodec::encode(preserved_segment)==
           RegionHandoffJournalLogSegmentCodec::encode(unchanged_segment),
       "preserve caller log segment output when magic validation fails");
 malformed_segment=segment_bytes.value_or(std::vector<std::uint8_t>{});
 if(malformed_segment.size()>=RegionHandoffJournalLogSegmentCodec::header_size()){
   for(std::size_t i=8;i<16;++i)malformed_segment[i]=0;
   const auto generation_checksum=region_handoff_journal_detail::checksum(
       std::span<const std::uint8_t>(malformed_segment.data(),24));
   for(int i=0;i<8;++i)malformed_segment[24+static_cast<std::size_t>(i)]=
       static_cast<std::uint8_t>(generation_checksum>>(56-8*i));
 }
 check(!RegionHandoffJournalLogSegmentCodec::decode(malformed_segment,preserved_segment)&&
       RegionHandoffJournalLogSegmentCodec::encode(preserved_segment)==
           RegionHandoffJournalLogSegmentCodec::encode(unchanged_segment),
       "preserve caller log segment output when generation is zero");
 auto exhausted_base_segment=segment_bytes.value_or(std::vector<std::uint8_t>{});
 if(exhausted_base_segment.size()>=RegionHandoffJournalLogSegmentCodec::header_size()){
   for(std::size_t i=16;i<24;++i)exhausted_base_segment[i]=0xff;
   const auto base_checksum=region_handoff_journal_detail::checksum(
       std::span<const std::uint8_t>(exhausted_base_segment.data(),24));
   for(int i=0;i<8;++i)exhausted_base_segment[24+static_cast<std::size_t>(i)]=
       static_cast<std::uint8_t>(base_checksum>>(56-8*i));
 }
 check(!RegionHandoffJournalLogSegmentCodec::decode(exhausted_base_segment,preserved_segment)&&
       RegionHandoffJournalLogSegmentCodec::encode(preserved_segment)==
           RegionHandoffJournalLogSegmentCodec::encode(unchanged_segment),
       "preserve caller log segment output when base sequence is exhausted");
 auto noncontiguous_segment=segment_bytes.value_or(std::vector<std::uint8_t>{});
 if(noncontiguous_segment.size()>=RegionHandoffJournalLogSegmentCodec::header_size()+88){
   noncontiguous_segment[32+15]=2;
   const auto record_checksum=region_handoff_journal_detail::checksum(
       std::span<const std::uint8_t>(noncontiguous_segment.data()+32,80));
   for(int i=0;i<8;++i)noncontiguous_segment[32+80+static_cast<std::size_t>(i)]=
       static_cast<std::uint8_t>(record_checksum>>(56-8*i));
 }
 check(!RegionHandoffJournalLogSegmentCodec::decode(noncontiguous_segment,preserved_segment)&&
       RegionHandoffJournalLogSegmentCodec::encode(preserved_segment)==
           RegionHandoffJournalLogSegmentCodec::encode(unchanged_segment),
       "preserve caller log segment output when record sequence is non-contiguous");
 auto exhausted_record_segment=segment_bytes.value_or(std::vector<std::uint8_t>{});
 if(exhausted_record_segment.size()>=RegionHandoffJournalLogSegmentCodec::header_size()+88){
   for(std::size_t i=16;i<24;++i)exhausted_record_segment[i]=0xff;
   const auto base_checksum=region_handoff_journal_detail::checksum(
       std::span<const std::uint8_t>(exhausted_record_segment.data(),24));
   for(int i=0;i<8;++i)exhausted_record_segment[24+static_cast<std::size_t>(i)]=
       static_cast<std::uint8_t>(base_checksum>>(56-8*i));
   for(std::size_t i=8;i<16;++i)exhausted_record_segment[32+i]=0xff;
   const auto record_checksum=region_handoff_journal_detail::checksum(
       std::span<const std::uint8_t>(exhausted_record_segment.data()+32,80));
   for(int i=0;i<8;++i)exhausted_record_segment[32+80+static_cast<std::size_t>(i)]=
       static_cast<std::uint8_t>(record_checksum>>(56-8*i));
 }
 check(!RegionHandoffJournalLogSegmentCodec::decode(exhausted_record_segment,preserved_segment)&&
       RegionHandoffJournalLogSegmentCodec::encode(preserved_segment)==
           RegionHandoffJournalLogSegmentCodec::encode(unchanged_segment),
       "preserve caller log segment output when record sequence reaches UINT64_MAX");
 malformed_segment=segment_bytes.value_or(std::vector<std::uint8_t>{});
 if(malformed_segment.size()>=RegionHandoffJournalLogSegmentCodec::header_size()+88){
   malformed_segment[32+56]=0xff;
   const auto record_checksum=region_handoff_journal_detail::checksum(
       std::span<const std::uint8_t>(malformed_segment.data()+32,80));
   for(int i=0;i<8;++i)malformed_segment[32+80+static_cast<std::size_t>(i)]=
       static_cast<std::uint8_t>(record_checksum>>(56-8*i));
 }
 check(!RegionHandoffJournalLogSegmentCodec::decode(malformed_segment,preserved_segment)&&
       RegionHandoffJournalLogSegmentCodec::encode(preserved_segment)==
           RegionHandoffJournalLogSegmentCodec::encode(unchanged_segment),
       "preserve caller log segment output when embedded record event is invalid");
 const auto segment_digest=segment_bytes
     ? RegionHandoffJournalLogSegmentCodec::digest(*segment_bytes) : 0;
 const auto segment_directory=std::filesystem::temp_directory_path()/
  ("dwe-handoff-log-segments-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalLogSegmentStore segment_store(segment_directory);
  FileRegionHandoffJournalCoordinationLock segment_lock(segment_directory/"journal.lock");
  check(segment_store.publish(segment,segment_lock)==RegionHandoffJournalLogSegmentStoreResult::LockNotHeld,
        "refuse log segment publication without journal-wide coordination lock");
  check(segment_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire journal lock before log segment publication");
  check(segment_store.publish(segment,segment_lock)==RegionHandoffJournalLogSegmentStoreResult::Durable,
        "publish immutable log segment generation");
  check(segment_store.publish(segment,segment_lock)==RegionHandoffJournalLogSegmentStoreResult::AlreadyExists,
        "identical log segment publication is idempotent");
  RegionHandoffJournalLogSegment loaded_segment;
  check(segment_store.load(segment.generation,segment.base_sequence,segment_digest,loaded_segment)&&
        loaded_segment.records.size()==1&&loaded_segment.records.front().transfer_id==9002,
        "load log segment with manifest generation, base and digest binding");
  const auto empty_store_segment=empty_segment;
  const auto empty_store_bytes=RegionHandoffJournalLogSegmentCodec::encode(empty_store_segment);
  const auto empty_store_digest=empty_store_bytes
      ? RegionHandoffJournalLogSegmentCodec::digest(*empty_store_bytes) : 0;
  check(empty_store_bytes&&
        segment_store.publish(empty_store_segment,segment_lock)==
            RegionHandoffJournalLogSegmentStoreResult::Durable,
        "publish valid empty immutable log segment generation");
  check(empty_store_bytes&&
        segment_store.publish(empty_store_segment,segment_lock)==
            RegionHandoffJournalLogSegmentStoreResult::AlreadyExists,
        "identical empty log segment publication is idempotent");
  RegionHandoffJournalLogSegment loaded_empty_segment{999,999,{r}};
  check(empty_store_bytes&&
        segment_store.load(empty_store_segment.generation,empty_store_segment.base_sequence,
                           empty_store_digest,loaded_empty_segment)&&
        loaded_empty_segment.generation==empty_store_segment.generation&&
        loaded_empty_segment.base_sequence==empty_store_segment.base_sequence&&
        loaded_empty_segment.records.empty(),
        "load empty immutable log segment with manifest generation, base and digest binding");
  auto conflicting_segment=segment;
  conflicting_segment.records.front().region={99};
  check(segment_store.publish(conflicting_segment,segment_lock)==RegionHandoffJournalLogSegmentStoreResult::Conflict,
        "refuse different bytes for an existing immutable log segment generation");
  auto unchanged_segment=loaded_segment;
  check(!segment_store.load(segment.generation,segment.base_sequence+1,segment_digest,loaded_segment)&&
        loaded_segment.base_sequence==unchanged_segment.base_sequence,
        "reject wrong manifest base without changing caller output");
  check(!segment_store.load(segment.generation,segment.base_sequence,segment_digest^1,loaded_segment)&&
        loaded_segment.base_sequence==unchanged_segment.base_sequence,
        "reject wrong manifest digest without changing caller output");
  const auto segment_file=segment_directory/
      ("log-segment-"+std::to_string(segment.generation)+".dwhl");
  {
   std::ofstream corrupt(segment_file,std::ios::binary|std::ios::trunc);
   const char damaged[]={'D','W','H','L'};corrupt.write(damaged,sizeof(damaged));
  }
  check(!segment_store.load(segment.generation,segment.base_sequence,segment_digest,loaded_segment)&&
        loaded_segment.base_sequence==unchanged_segment.base_sequence,
        "reject corrupt log segment without changing caller output");
  std::error_code remove_segment_error;
  std::filesystem::remove(segment_file,remove_segment_error);
  check(!remove_segment_error,"remove corrupt segment before ambiguous-read fixture");
  std::error_code create_segment_directory_error;
  std::filesystem::create_directory(segment_file,create_segment_directory_error);
  check(!create_segment_directory_error,"create segment directory for ambiguous-read fixture");
  if(!create_segment_directory_error){
   const auto before_io_error=loaded_segment;
   check(segment_store.load_result(segment.generation,segment.base_sequence,segment_digest,loaded_segment)==
         FileRegionHandoffJournalLoadResult::IoError&&
         loaded_segment.generation==before_io_error.generation&&
         loaded_segment.base_sequence==before_io_error.base_sequence&&
         loaded_segment.records.size()==before_io_error.records.size()&&
         loaded_segment.records.front().transfer_id==before_io_error.records.front().transfer_id,
         "preserve caller segment output when file read fails ambiguously");
   std::error_code cleanup_segment_directory_error;
   std::filesystem::remove_all(segment_file,cleanup_segment_directory_error);
   check(!cleanup_segment_directory_error,"remove ambiguous segment directory fixture");
  }
 }
#ifndef _WIN32
 // Segment publication and recovery remain bound to the opened directory after rename.
 const auto pinned_segment_parent=std::filesystem::temp_directory_path()/
  ("dwe-handoff-segment-pinned-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto pinned_segment_directory=pinned_segment_parent/"store";
 const auto moved_segment_directory=pinned_segment_parent/"moved";
 {
  FileRegionHandoffJournalLogSegmentStore pinned_store(pinned_segment_directory);
  FileRegionHandoffJournalCoordinationLock pinned_lock(pinned_segment_parent/"journal.lock");
  check(pinned_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for pinned segment directory regression");
  std::error_code rename_segment_error;
  std::filesystem::rename(pinned_segment_directory,moved_segment_directory,rename_segment_error);
  check(!rename_segment_error,"rename pinned segment directory");
  if(!rename_segment_error) {
   std::filesystem::create_directory(pinned_segment_directory,rename_segment_error);
   check(!rename_segment_error,"create replacement segment directory");
   check(pinned_store.publish(segment,pinned_lock)==RegionHandoffJournalLogSegmentStoreResult::Durable,
         "publish segment through pinned directory after pathname replacement");
   RegionHandoffJournalLogSegment pinned_out;
   check(pinned_store.load(segment.generation,segment.base_sequence,segment_digest,pinned_out)&&
         pinned_out.records.size()==1&&pinned_out.records.front().transfer_id==9002,
         "load segment through pinned directory after pathname replacement");
   check(std::filesystem::exists(moved_segment_directory/
             ("log-segment-"+std::to_string(segment.generation)+".dwhl"))&&
         !std::filesystem::exists(pinned_segment_directory/
             ("log-segment-"+std::to_string(segment.generation)+".dwhl")),
         "keep segment publication out of replacement directory");
  }
 }
 std::error_code pinned_segment_cleanup_error;
 std::filesystem::remove_all(pinned_segment_parent,pinned_segment_cleanup_error);
 check(!pinned_segment_cleanup_error,"remove pinned segment directory test fixture");
#endif
#ifndef _WIN32
 // Segment publication and recovery must reject a detached pinned directory.
 const auto unlinked_segment_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-unlinked-segments-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto unlinked_segment_dir=unlinked_segment_root/"store";
 std::filesystem::create_directories(unlinked_segment_dir);
 {
  FileRegionHandoffJournalLogSegmentStore unlinked_segment_store(unlinked_segment_dir);
  FileRegionHandoffJournalCoordinationLock unlinked_segment_lock(unlinked_segment_root/"journal.lock");
  check(unlinked_segment_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for unlinked log segment directory regression");
  std::error_code remove_unlinked_segment_error;
  std::filesystem::remove(unlinked_segment_dir,remove_unlinked_segment_error);
  check(!remove_unlinked_segment_error,"unlink empty pinned log segment directory fixture");
  check(unlinked_segment_store.publish(segment,unlinked_segment_lock)==
        RegionHandoffJournalLogSegmentStoreResult::IoError,
        "refuse log segment publication into unlinked parent directory");
  RegionHandoffJournalLogSegment unlinked_segment_loaded=segment;
  check(unlinked_segment_store.load_result(segment.generation,segment.base_sequence,segment_digest,
                                           unlinked_segment_loaded)==FileRegionHandoffJournalLoadResult::IoError&&
        unlinked_segment_loaded.generation==segment.generation&&
        unlinked_segment_loaded.records.size()==segment.records.size()&&
        unlinked_segment_loaded.records.front().transfer_id==segment.records.front().transfer_id,
        "refuse log segment recovery from unlinked parent directory without changing output");
 }
 std::error_code unlinked_segment_cleanup_error;
 std::filesystem::remove_all(unlinked_segment_root,unlinked_segment_cleanup_error);
 check(!unlinked_segment_cleanup_error,"remove unlinked log segment directory fixture");
#endif
 // An oversized immutable segment is an occupied generation, not an ambiguous I/O failure.
 const auto oversized_segment_directory=std::filesystem::temp_directory_path()/
  ("dwe-handoff-segment-oversized-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  const auto encoded=RegionHandoffJournalLogSegmentCodec::encode(segment);
  if(encoded){
   const auto limit=encoded->size()+1;
   FileRegionHandoffJournalLogSegmentStore bounded_existing_store(oversized_segment_directory,limit);
   FileRegionHandoffJournalCoordinationLock bounded_existing_lock(oversized_segment_directory/"journal.lock");
   check(bounded_existing_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
         "acquire lock for oversized log segment generation conflict test");
   const auto occupied=oversized_segment_directory/
       ("log-segment-"+std::to_string(segment.generation)+".dwhl");
   {
    std::ofstream file(occupied,std::ios::binary|std::ios::trunc);
    std::vector<std::uint8_t> bytes(limit+1,0xA5);
    file.write(reinterpret_cast<const char*>(bytes.data()),static_cast<std::streamsize>(bytes.size()));
   }
   check(bounded_existing_store.publish(segment,bounded_existing_lock)==
         RegionHandoffJournalLogSegmentStoreResult::Conflict,
         "classify oversized existing log segment generation as immutable conflict");
   check(std::filesystem::file_size(occupied)==limit+1,
         "preserve oversized log segment generation after conflict");
  }
 }
 std::error_code oversized_segment_cleanup_error;
 std::filesystem::remove_all(oversized_segment_directory,oversized_segment_cleanup_error);
 check(!oversized_segment_cleanup_error,"remove oversized log segment conflict test directory");

 std::error_code segment_cleanup_error;
 std::filesystem::remove_all(segment_directory,segment_cleanup_error);
 check(!segment_cleanup_error,"remove log segment generation test directory");

 // Versioned manifest codec binds immutable checkpoint/log generations to a base sequence.
 RegionHandoffJournalManifest manifest{3,checkpoint.generation,11,
     checkpoint.last_global_sequence,
     region_handoff_journal_detail::checksum(*checkpoint_bytes),
     segment_digest};
 auto manifest_bytes=RegionHandoffJournalManifestCodec::encode(manifest);
 RegionHandoffJournalManifest manifest_decoded;
 check(manifest_bytes&&manifest_bytes->size()==64&&
       RegionHandoffJournalManifestCodec::decode(*manifest_bytes,manifest_decoded)&&
       manifest_decoded.generation==manifest.generation&&
       manifest_decoded.checkpoint_generation==manifest.checkpoint_generation&&
       manifest_decoded.log_generation==manifest.log_generation&&
       manifest_decoded.base_sequence==manifest.base_sequence&&
       manifest_decoded.checkpoint_digest==manifest.checkpoint_digest&&
       manifest_decoded.log_segment_digest==manifest.log_segment_digest,
       "round-trip versioned checkpoint and log manifest");
 auto corrupt_manifest=manifest_bytes.value_or(std::vector<std::uint8_t>{});
 if(!corrupt_manifest.empty()) corrupt_manifest[12]^=1;
 check(!RegionHandoffJournalManifestCodec::decode(corrupt_manifest,manifest_decoded),
       "reject manifest checksum corruption");
 const RegionHandoffJournalManifest unchanged_manifest{900,901,902,903,904,905};
 auto preserved_manifest=unchanged_manifest;
 check(!RegionHandoffJournalManifestCodec::decode(corrupt_manifest,preserved_manifest)&&
       preserved_manifest.generation==unchanged_manifest.generation&&
       preserved_manifest.checkpoint_generation==unchanged_manifest.checkpoint_generation&&
       preserved_manifest.log_generation==unchanged_manifest.log_generation&&
       preserved_manifest.base_sequence==unchanged_manifest.base_sequence&&
       preserved_manifest.checkpoint_digest==unchanged_manifest.checkpoint_digest&&
       preserved_manifest.log_segment_digest==unchanged_manifest.log_segment_digest,
       "preserve caller manifest output when checksum validation fails");
 auto unsupported_manifest=manifest_bytes.value_or(std::vector<std::uint8_t>{});
 if(unsupported_manifest.size()==64){
   unsupported_manifest[7]=2;
   const auto version_checksum=region_handoff_journal_detail::checksum(
       std::span<const std::uint8_t>(unsupported_manifest.data(),56));
   for(int i=0;i<8;++i)unsupported_manifest[56+static_cast<std::size_t>(i)]=
       static_cast<std::uint8_t>(version_checksum>>(56-8*i));
 }
 check(!RegionHandoffJournalManifestCodec::decode(unsupported_manifest,preserved_manifest)&&
       preserved_manifest.generation==unchanged_manifest.generation&&
       preserved_manifest.checkpoint_generation==unchanged_manifest.checkpoint_generation&&
       preserved_manifest.log_generation==unchanged_manifest.log_generation&&
       preserved_manifest.base_sequence==unchanged_manifest.base_sequence&&
       preserved_manifest.checkpoint_digest==unchanged_manifest.checkpoint_digest&&
       preserved_manifest.log_segment_digest==unchanged_manifest.log_segment_digest,
       "preserve caller manifest output when version validation fails");
 auto invalid_manifest=manifest;invalid_manifest.log_generation=0;
 check(!RegionHandoffJournalManifestCodec::encode(invalid_manifest),
       "reject manifest without a log generation");

 // Immutable filesystem checkpoint generations: durable publication, reopen,
 // idempotent retry, conflicting generation, corruption and size bounds.
 const auto checkpoint_directory=std::filesystem::temp_directory_path()/
  ("dwe-handoff-checkpoints-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCheckpointStore checkpoint_store(checkpoint_directory);
  FileRegionHandoffJournalCoordinationLock checkpoint_lock(checkpoint_directory/"journal.lock");
  check(checkpoint_store.publish(checkpoint,checkpoint_lock)==RegionHandoffJournalCheckpointStoreResult::LockNotHeld,
        "refuse checkpoint publication without journal-wide coordination lock");
  check(checkpoint_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire journal lock before checkpoint publication");
  check(checkpoint_store.publish(checkpoint,checkpoint_lock)==RegionHandoffJournalCheckpointStoreResult::Durable,
        "publish immutable checkpoint generation");
  check(checkpoint_store.publish(checkpoint,checkpoint_lock)==RegionHandoffJournalCheckpointStoreResult::AlreadyExists,
        "identical checkpoint generation publication is idempotent");
  RegionHandoffJournalCheckpoint loaded_checkpoint;
  check(checkpoint_store.load(checkpoint.generation,loaded_checkpoint)&&
        loaded_checkpoint.generation==checkpoint.generation&&
        loaded_checkpoint.last_global_sequence==checkpoint.last_global_sequence&&
        loaded_checkpoint.latest_records.size()==checkpoint.latest_records.size(),
        "load and decode published checkpoint after reopen");
  auto conflicting_checkpoint=checkpoint;
  conflicting_checkpoint.last_global_sequence++;
  check(checkpoint_store.publish(conflicting_checkpoint,checkpoint_lock)==RegionHandoffJournalCheckpointStoreResult::InvalidCheckpoint,
        "reject structurally invalid checkpoint before publication");
  conflicting_checkpoint=checkpoint;
  conflicting_checkpoint.latest_records.front().event=RegionHandoffJournalEvent::ReconciliationRequired;
  check(checkpoint_store.publish(conflicting_checkpoint,checkpoint_lock)==RegionHandoffJournalCheckpointStoreResult::Conflict,
        "refuse different bytes for an existing immutable generation");
  const auto checkpoint_file=checkpoint_directory/
      ("checkpoint-"+std::to_string(checkpoint.generation)+".dwhc");
  {
   std::ofstream corrupt(checkpoint_file,std::ios::binary|std::ios::trunc);
   const char damaged[]={'D','W','H','C'};corrupt.write(damaged,sizeof(damaged));
  }
  const auto unchanged_checkpoint=loaded_checkpoint;
  check(!checkpoint_store.load(checkpoint.generation,loaded_checkpoint)&&
        loaded_checkpoint.generation==unchanged_checkpoint.generation&&
        loaded_checkpoint.last_global_sequence==unchanged_checkpoint.last_global_sequence,
        "reject corrupt checkpoint without changing caller output");
  std::error_code remove_checkpoint_error;
  std::filesystem::remove(checkpoint_file,remove_checkpoint_error);
  check(!remove_checkpoint_error,"remove corrupt checkpoint before ambiguous-read fixture");
  std::error_code create_checkpoint_directory_error;
  std::filesystem::create_directory(checkpoint_file,create_checkpoint_directory_error);
  check(!create_checkpoint_directory_error,"create checkpoint directory for ambiguous-read fixture");
  if(!create_checkpoint_directory_error){
   const auto before_io_error=loaded_checkpoint;
   check(checkpoint_store.load_result(checkpoint.generation,loaded_checkpoint)==
         FileRegionHandoffJournalLoadResult::IoError&&
         loaded_checkpoint.generation==before_io_error.generation&&
         loaded_checkpoint.last_global_sequence==before_io_error.last_global_sequence&&
         loaded_checkpoint.latest_records.size()==before_io_error.latest_records.size(),
         "preserve caller checkpoint output when file read fails ambiguously");
   std::error_code cleanup_checkpoint_directory_error;
   std::filesystem::remove_all(checkpoint_file,cleanup_checkpoint_directory_error);
   check(!cleanup_checkpoint_directory_error,"remove ambiguous checkpoint directory fixture");
  }
 }
 {
  FileRegionHandoffJournalCheckpointStore bounded_store(checkpoint_directory,40);
  FileRegionHandoffJournalCoordinationLock bounded_lock(checkpoint_directory/"journal.lock");
  check(bounded_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire journal lock before bounded checkpoint validation");
  check(bounded_store.publish(checkpoint,bounded_lock)==RegionHandoffJournalCheckpointStoreResult::InvalidCheckpoint,
        "enforce checkpoint store maximum byte size");
 }
#ifndef _WIN32
 // Checkpoint operations stay attached to the directory opened by the store,
 // even if its configured pathname is renamed and replaced afterwards.
 const auto pinned_checkpoint_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-pinned-checkpoints-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto pinned_checkpoint_dir=pinned_checkpoint_root/"store";
 const auto moved_checkpoint_dir=pinned_checkpoint_root/"store-moved";
 std::filesystem::create_directories(pinned_checkpoint_dir);
 {
  FileRegionHandoffJournalCheckpointStore pinned_checkpoint_store(pinned_checkpoint_dir);
  FileRegionHandoffJournalCoordinationLock pinned_checkpoint_lock(pinned_checkpoint_dir/"journal.lock");
  check(pinned_checkpoint_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for pinned checkpoint directory regression");
  std::filesystem::rename(pinned_checkpoint_dir,moved_checkpoint_dir);
  std::filesystem::create_directories(pinned_checkpoint_dir);
  check(pinned_checkpoint_store.publish(checkpoint,pinned_checkpoint_lock)==
            RegionHandoffJournalCheckpointStoreResult::Durable,
        "publish checkpoint through pinned directory after path replacement");
  RegionHandoffJournalCheckpoint pinned_checkpoint_loaded;
  check(pinned_checkpoint_store.load(checkpoint.generation,pinned_checkpoint_loaded),
        "load checkpoint through pinned directory after path replacement");
 }
 check(std::filesystem::exists(moved_checkpoint_dir/
       ("checkpoint-"+std::to_string(checkpoint.generation)+".dwhc")),
       "checkpoint is written into renamed original directory");
 check(!std::filesystem::exists(pinned_checkpoint_dir/
       ("checkpoint-"+std::to_string(checkpoint.generation)+".dwhc")),
       "checkpoint is not written into replacement directory");
 std::error_code pinned_checkpoint_cleanup_error;
 std::filesystem::remove_all(pinned_checkpoint_root,pinned_checkpoint_cleanup_error);
 check(!pinned_checkpoint_cleanup_error,"remove pinned checkpoint directory fixture");
#endif
#ifndef _WIN32
 // A checkpoint store must not publish into or read from an unlinked pinned directory.
 const auto unlinked_checkpoint_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-unlinked-checkpoints-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto unlinked_checkpoint_dir=unlinked_checkpoint_root/"store";
 std::filesystem::create_directories(unlinked_checkpoint_dir);
 {
  FileRegionHandoffJournalCheckpointStore unlinked_checkpoint_store(unlinked_checkpoint_dir);
  FileRegionHandoffJournalCoordinationLock unlinked_checkpoint_lock(unlinked_checkpoint_root/"journal.lock");
  check(unlinked_checkpoint_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for unlinked checkpoint directory regression");
  std::error_code remove_unlinked_checkpoint_error;
  std::filesystem::remove(unlinked_checkpoint_dir,remove_unlinked_checkpoint_error);
  check(!remove_unlinked_checkpoint_error,"unlink empty pinned checkpoint directory fixture");
  check(unlinked_checkpoint_store.publish(checkpoint,unlinked_checkpoint_lock)==
        RegionHandoffJournalCheckpointStoreResult::IoError,
        "refuse checkpoint publication into unlinked parent directory");
  RegionHandoffJournalCheckpoint unlinked_checkpoint_loaded;
  check(unlinked_checkpoint_store.load_result(checkpoint.generation,unlinked_checkpoint_loaded)==
        FileRegionHandoffJournalLoadResult::IoError,
        "refuse checkpoint read from unlinked parent directory");
 }
 std::error_code unlinked_checkpoint_cleanup_error;
 std::filesystem::remove_all(unlinked_checkpoint_root,unlinked_checkpoint_cleanup_error);
 check(!unlinked_checkpoint_cleanup_error,"remove unlinked checkpoint directory fixture");
#endif

 // An oversized immutable generation is occupied data, not an I/O failure.
 const auto oversized_checkpoint_directory=std::filesystem::temp_directory_path()/
  ("dwe-handoff-checkpoint-oversized-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  const auto encoded=RegionHandoffJournalCheckpointCodec::encode(checkpoint);
  if(encoded){
   const auto limit=encoded->size()+1;
   FileRegionHandoffJournalCheckpointStore bounded_existing_store(oversized_checkpoint_directory,limit);
   FileRegionHandoffJournalCoordinationLock bounded_existing_lock(oversized_checkpoint_directory/"journal.lock");
   check(bounded_existing_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
         "acquire lock for oversized checkpoint generation conflict test");
   const auto occupied=oversized_checkpoint_directory/
       ("checkpoint-"+std::to_string(checkpoint.generation)+".dwhc");
   {
    std::ofstream file(occupied,std::ios::binary|std::ios::trunc);
    std::vector<std::uint8_t> bytes(limit+1,0xA5);
    file.write(reinterpret_cast<const char*>(bytes.data()),static_cast<std::streamsize>(bytes.size()));
   }
   check(bounded_existing_store.publish(checkpoint,bounded_existing_lock)==
         RegionHandoffJournalCheckpointStoreResult::Conflict,
         "classify oversized existing checkpoint generation as immutable conflict");
   check(std::filesystem::file_size(occupied)==limit+1,
         "preserve oversized checkpoint generation after conflict");
  }
 }
 std::error_code oversized_checkpoint_cleanup_error;
 std::filesystem::remove_all(oversized_checkpoint_directory,oversized_checkpoint_cleanup_error);
 check(!oversized_checkpoint_cleanup_error,"remove oversized checkpoint conflict test directory");

 std::error_code checkpoint_cleanup_error;
 std::filesystem::remove_all(checkpoint_directory,checkpoint_cleanup_error);
 check(!checkpoint_cleanup_error,"remove checkpoint generation test directory");

 // Active/previous manifest publication preserves the last committed generation.
 const auto manifest_directory=std::filesystem::temp_directory_path()/
  ("dwe-handoff-manifests-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalManifestStore manifest_store(manifest_directory);
  FileRegionHandoffJournalCoordinationLock manifest_lock(manifest_directory/"journal.lock");
  check(manifest_store.publish(manifest,manifest_lock)==RegionHandoffJournalManifestStoreResult::LockNotHeld,
        "refuse manifest publication without journal-wide coordination lock");
  check(manifest_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock before manifest publication");
  check(manifest_store.publish(manifest,manifest_lock)==RegionHandoffJournalManifestStoreResult::Durable,
        "publish first active manifest");
  check(manifest_store.publish(manifest,manifest_lock)==RegionHandoffJournalManifestStoreResult::AlreadyCurrent,
        "identical active manifest publication is idempotent");
  auto next_manifest=manifest;next_manifest.generation=4;next_manifest.log_generation=12;
  check(manifest_store.publish(next_manifest,manifest_lock)==RegionHandoffJournalManifestStoreResult::Durable,
        "publish newer manifest and preserve previous generation");
  check(manifest_store.publish(manifest,manifest_lock)==RegionHandoffJournalManifestStoreResult::StaleGeneration,
        "reject stale manifest generation");
  std::vector<RegionHandoffJournalManifest> candidates;
  check(manifest_store.load_candidates(candidates)&&candidates.size()==2&&
        candidates[0].generation==4&&candidates[1].generation==3,
        "load active then previous manifest candidates");
  {
   std::ofstream corrupt(manifest_directory/"manifest.active.dwhm",
                        std::ios::binary|std::ios::trunc);
   const char invalid[]={'D','W','H','M'};corrupt.write(invalid,sizeof(invalid));
  }
  check(manifest_store.load_candidates(candidates)&&candidates.size()==1&&
        candidates.front().generation==3,
        "fall back to valid previous manifest when active is corrupt");
  auto stale_repair=next_manifest;stale_repair.generation=3;
  check(manifest_store.publish(stale_repair,manifest_lock)==
        RegionHandoffJournalManifestStoreResult::StaleGeneration,
        "reject corrupt-active repair that does not advance beyond previous generation");
  check(std::filesystem::file_size(manifest_directory/"manifest.active.dwhm")==4&&
        std::filesystem::file_size(manifest_directory/"manifest.previous.dwhm")==64,
        "preserve corrupt active and valid previous files after stale repair rejection");
  auto repaired_manifest=next_manifest;repaired_manifest.generation=5;
  check(manifest_store.publish(repaired_manifest,manifest_lock)==RegionHandoffJournalManifestStoreResult::Durable,
        "repair corrupt active manifest without overwriting the valid previous generation");
  check(manifest_store.load_candidates(candidates)&&candidates.size()==2&&
        candidates[0].generation==5&&candidates[1].generation==3,
        "retain previous valid manifest after active manifest repair");
  // A corrupt fallback must stop active-manifest repair before replacing either file.
  if(manifest_bytes){
   auto damaged_previous=*manifest_bytes;damaged_previous[12]^=1;
   {
    std::ofstream corrupt_previous(manifest_directory/"manifest.previous.dwhm",
                                   std::ios::binary|std::ios::trunc);
    corrupt_previous.write(reinterpret_cast<const char*>(damaged_previous.data()),
                           static_cast<std::streamsize>(damaged_previous.size()));
   }
   {
    std::ofstream corrupt_active(manifest_directory/"manifest.active.dwhm",
                                 std::ios::binary|std::ios::trunc);
    const char truncated[]={'D','W','H','M'};
    corrupt_active.write(truncated,sizeof(truncated));
   }
   auto blocked_repair=next_manifest;blocked_repair.generation=6;
   check(manifest_store.publish(blocked_repair,manifest_lock)==
         RegionHandoffJournalManifestStoreResult::InvalidManifest,
         "refuse active-manifest repair when the previous fallback is corrupt");
   check(!manifest_store.load_candidates(candidates)&&candidates.empty()&&
         std::filesystem::file_size(manifest_directory/"manifest.active.dwhm")==4&&
         std::filesystem::file_size(manifest_directory/"manifest.previous.dwhm")==64,
         "leave both corrupt manifests untouched when fallback validation fails");
  }
  auto invalid_manifest=next_manifest;invalid_manifest.generation=0;
  check(manifest_store.publish(invalid_manifest,manifest_lock)==RegionHandoffJournalManifestStoreResult::InvalidManifest,
        "reject invalid manifest before filesystem publication");
 }
#ifndef _WIN32
 // Manifest publication and recovery must reject a detached pinned directory.
 const auto unlinked_manifest_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-unlinked-manifests-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto unlinked_manifest_dir=unlinked_manifest_root/"store";
 std::filesystem::create_directories(unlinked_manifest_dir);
 {
  FileRegionHandoffJournalManifestStore unlinked_manifest_store(unlinked_manifest_dir);
  FileRegionHandoffJournalCoordinationLock unlinked_manifest_lock(unlinked_manifest_root/"journal.lock");
  check(unlinked_manifest_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for unlinked manifest directory regression");
  std::error_code remove_unlinked_manifest_error;
  std::filesystem::remove(unlinked_manifest_dir,remove_unlinked_manifest_error);
  check(!remove_unlinked_manifest_error,"unlink empty pinned manifest directory fixture");
  check(unlinked_manifest_store.publish(manifest,unlinked_manifest_lock)==
        RegionHandoffJournalManifestStoreResult::IoError,
        "refuse manifest publication into unlinked parent directory");
  std::vector<RegionHandoffJournalManifest> unlinked_manifest_candidates;
  std::size_t unlinked_active_count=7;
  check(unlinked_manifest_store.load_candidates_result(unlinked_manifest_candidates,&unlinked_active_count)==
        FileRegionHandoffJournalLoadResult::IoError&&unlinked_manifest_candidates.empty()&&
        unlinked_active_count==0,
        "refuse manifest recovery from unlinked parent directory");
 }
 std::error_code unlinked_manifest_cleanup_error;
 std::filesystem::remove_all(unlinked_manifest_root,unlinked_manifest_cleanup_error);
 check(!unlinked_manifest_cleanup_error,"remove unlinked manifest directory fixture");
#endif

 // A corrupt first active manifest can be repaired even when no previous
 // generation exists; absence of a fallback is not itself an I/O failure.
 const auto no_previous_directory=std::filesystem::temp_directory_path()/
  ("dwe-handoff-manifest-no-previous-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalManifestStore no_previous_store(no_previous_directory);
  FileRegionHandoffJournalCoordinationLock no_previous_lock(no_previous_directory/"journal.lock");
  check(no_previous_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for first-generation manifest repair test");
  check(no_previous_store.publish(manifest,no_previous_lock)==RegionHandoffJournalManifestStoreResult::Durable,
        "publish first manifest before corrupting active without a previous generation");
  {
   std::ofstream corrupt(no_previous_directory/"manifest.active.dwhm",std::ios::binary|std::ios::trunc);
   const char truncated[]={'D','W','H','M'};
   corrupt.write(truncated,sizeof(truncated));
  }
  auto repair_without_previous=manifest;repair_without_previous.generation=4;
  check(no_previous_store.publish(repair_without_previous,no_previous_lock)==
        RegionHandoffJournalManifestStoreResult::Durable,
        "repair corrupt first active manifest when no previous manifest exists");
 }
 std::error_code no_previous_cleanup_error;
 std::filesystem::remove_all(no_previous_directory,no_previous_cleanup_error);
 check(!no_previous_cleanup_error,"remove no-previous manifest repair test directory");

 // A missing active manifest must not permit rollback behind the retained previous generation.
 const auto missing_active_directory=std::filesystem::temp_directory_path()/
  ("dwe-handoff-manifest-missing-active-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalManifestStore missing_active_store(missing_active_directory);
  FileRegionHandoffJournalCoordinationLock missing_active_lock(missing_active_directory/"journal.lock");
  check(missing_active_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for missing-active manifest regression");
  auto generation_three=manifest;
  auto generation_four=manifest;generation_four.generation=4;generation_four.log_generation=12;
  check(missing_active_store.publish(generation_three,missing_active_lock)==RegionHandoffJournalManifestStoreResult::Durable&&
        missing_active_store.publish(generation_four,missing_active_lock)==RegionHandoffJournalManifestStoreResult::Durable,
        "seed active and previous manifests before removing active");
  std::error_code remove_active_error;
  std::filesystem::remove(missing_active_directory/"manifest.active.dwhm",remove_active_error);
  check(!remove_active_error,"remove active manifest while retaining previous generation");
  check(missing_active_store.publish(generation_three,missing_active_lock)==
        RegionHandoffJournalManifestStoreResult::StaleGeneration,
        "reject stale publication when active manifest is missing and previous remains");
  std::vector<RegionHandoffJournalManifest> missing_active_candidates;
  check(missing_active_store.load_candidates(missing_active_candidates)&&
        missing_active_candidates.size()==1&&missing_active_candidates.front().generation==3,
        "preserve previous generation after stale missing-active publication");
  auto generation_five=manifest;generation_five.generation=5;generation_five.log_generation=13;
  check(missing_active_store.publish(generation_five,missing_active_lock)==
        RegionHandoffJournalManifestStoreResult::Durable,
        "allow missing-active repair with generation newer than previous");
  check(missing_active_store.load_candidates(missing_active_candidates)&&
        missing_active_candidates.size()==2&&missing_active_candidates[0].generation==5&&
        missing_active_candidates[1].generation==3,
        "publish newer active manifest while retaining previous fallback");
 }
 std::error_code missing_active_cleanup_error;
 std::filesystem::remove_all(missing_active_directory,missing_active_cleanup_error);
 check(!missing_active_cleanup_error,"remove missing-active manifest test directory");


 // An ambiguous active-manifest read must not be mistaken for corruption by
 // the publisher or allow it to replace the last known previous generation.
 const auto unreadable_active_directory=std::filesystem::temp_directory_path()/
  ("dwe-handoff-manifest-unreadable-active-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalManifestStore unreadable_active_store(unreadable_active_directory);
  FileRegionHandoffJournalCoordinationLock unreadable_active_lock(unreadable_active_directory/"journal.lock");
  check(unreadable_active_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for unreadable-active publication regression");
  auto unreadable_generation_three=manifest;
  auto unreadable_generation_four=manifest;unreadable_generation_four.generation=4;unreadable_generation_four.log_generation=12;
  auto unreadable_generation_five=manifest;unreadable_generation_five.generation=5;unreadable_generation_five.log_generation=13;
  check(unreadable_active_store.publish(unreadable_generation_three,unreadable_active_lock)==RegionHandoffJournalManifestStoreResult::Durable&&
        unreadable_active_store.publish(unreadable_generation_four,unreadable_active_lock)==RegionHandoffJournalManifestStoreResult::Durable,
        "seed active and previous manifests before ambiguous active read");
  const auto unreadable_active_path=unreadable_active_directory/"manifest.active.dwhm";
  std::error_code unreadable_active_error;
  std::filesystem::remove(unreadable_active_path,unreadable_active_error);
  check(!unreadable_active_error,"remove active manifest before unreadable-active publisher fixture");
  std::filesystem::create_directory(unreadable_active_path,unreadable_active_error);
  check(!unreadable_active_error,"create unreadable active-manifest directory for publisher fixture");
  if(!unreadable_active_error){
   check(unreadable_active_store.publish(unreadable_generation_five,unreadable_active_lock)==
         RegionHandoffJournalManifestStoreResult::Indeterminate,
         "refuse publication when active manifest read is ambiguous");
   check(std::filesystem::is_directory(unreadable_active_path)&&
         std::filesystem::file_size(unreadable_active_directory/"manifest.previous.dwhm")==64,
         "preserve unreadable active path and previous manifest after indeterminate publication");
  }
 }
 std::error_code unreadable_active_cleanup_error;
 std::filesystem::remove_all(unreadable_active_directory,unreadable_active_cleanup_error);
 check(!unreadable_active_cleanup_error,"remove unreadable-active manifest publication test directory");


 // An ambiguous previous-manifest read must also stop publication before
 // replacing the valid active generation.
 const auto unreadable_previous_directory=std::filesystem::temp_directory_path()/
  ("dwe-handoff-manifest-unreadable-previous-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalManifestStore unreadable_previous_store(unreadable_previous_directory);
  FileRegionHandoffJournalCoordinationLock unreadable_previous_lock(unreadable_previous_directory/"journal.lock");
  check(unreadable_previous_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for unreadable-previous publication regression");
  auto unreadable_previous_generation_three=manifest;
  auto unreadable_previous_generation_four=manifest;unreadable_previous_generation_four.generation=4;unreadable_previous_generation_four.log_generation=12;
  auto unreadable_previous_generation_five=manifest;unreadable_previous_generation_five.generation=5;unreadable_previous_generation_five.log_generation=13;
  check(unreadable_previous_store.publish(unreadable_previous_generation_three,unreadable_previous_lock)==RegionHandoffJournalManifestStoreResult::Durable&&
        unreadable_previous_store.publish(unreadable_previous_generation_four,unreadable_previous_lock)==RegionHandoffJournalManifestStoreResult::Durable,
        "seed active and previous manifests before ambiguous previous read");
  // Force the publisher down the corrupt-active recovery path, where it
  // must read the previous manifest before replacing the active file.
  {
   std::ofstream corrupt_active(unreadable_previous_directory/"manifest.active.dwhm",
                                std::ios::binary|std::ios::trunc);
   const char truncated[]={'D','W','H','M'};
   corrupt_active.write(truncated,sizeof(truncated));
  }
  check(std::filesystem::file_size(unreadable_previous_directory/"manifest.active.dwhm")==4,
        "corrupt active manifest before ambiguous previous read");
  const auto unreadable_previous_path=unreadable_previous_directory/"manifest.previous.dwhm";
  std::error_code unreadable_previous_error;
  std::filesystem::remove(unreadable_previous_path,unreadable_previous_error);
  check(!unreadable_previous_error,"remove previous manifest before unreadable-previous publisher fixture");
  std::filesystem::create_directory(unreadable_previous_path,unreadable_previous_error);
  check(!unreadable_previous_error,"create unreadable previous-manifest directory for publisher fixture");
  if(!unreadable_previous_error){
   check(unreadable_previous_store.publish(unreadable_previous_generation_five,unreadable_previous_lock)==
         RegionHandoffJournalManifestStoreResult::Indeterminate,
         "refuse publication when previous manifest read is ambiguous");
   check(std::filesystem::file_size(unreadable_previous_directory/"manifest.active.dwhm")==4&&
         std::filesystem::is_directory(unreadable_previous_path),
         "preserve valid active manifest and unreadable previous path after indeterminate publication");
  }
 }
 std::error_code unreadable_previous_cleanup_error;
 std::filesystem::remove_all(unreadable_previous_directory,unreadable_previous_cleanup_error);
 check(!unreadable_previous_cleanup_error,"remove unreadable-previous manifest publication test directory");

 std::error_code manifest_cleanup_error;
 std::filesystem::remove_all(manifest_directory,manifest_cleanup_error);
 check(!manifest_cleanup_error,"remove manifest store test directory");

#ifndef _WIN32
 const auto pinned_manifest_parent=std::filesystem::temp_directory_path()/
  ("dwe-handoff-manifest-pinned-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 const auto pinned_manifest_directory=pinned_manifest_parent/"store";
 const auto moved_manifest_directory=pinned_manifest_parent/"moved";
 {
  FileRegionHandoffJournalManifestStore pinned_store(pinned_manifest_directory);
  FileRegionHandoffJournalCoordinationLock pinned_lock(pinned_manifest_parent/"journal.lock");
  check(pinned_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for pinned manifest directory regression");
  std::error_code rename_manifest_error;
  std::filesystem::rename(pinned_manifest_directory,moved_manifest_directory,rename_manifest_error);
  check(!rename_manifest_error,"rename pinned manifest directory");
  if(!rename_manifest_error) {
   std::filesystem::create_directory(pinned_manifest_directory,rename_manifest_error);
   check(!rename_manifest_error,"create replacement manifest directory");
   auto pinned_generation=manifest;pinned_generation.generation=17;pinned_generation.log_generation=27;
   check(pinned_store.publish(pinned_generation,pinned_lock)==RegionHandoffJournalManifestStoreResult::Durable,
         "publish manifest through pinned directory after pathname replacement");
   std::vector<RegionHandoffJournalManifest> pinned_candidates;
   check(pinned_store.load_candidates(pinned_candidates)&&pinned_candidates.size()==1&&pinned_candidates.front().generation==17,
         "load manifest through pinned directory after pathname replacement");
   check(std::filesystem::exists(moved_manifest_directory/"manifest.active.dwhm")&&
         !std::filesystem::exists(pinned_manifest_directory/"manifest.active.dwhm"),
         "keep manifest publication out of replacement directory");
  }
 }
 std::error_code pinned_manifest_cleanup_error;
 std::filesystem::remove_all(pinned_manifest_parent,pinned_manifest_cleanup_error);
 check(!pinned_manifest_cleanup_error,"remove pinned manifest directory test fixture");
#endif

 // The generation publisher writes immutable checkpoint and log files first,
 // then commits them with the active manifest as the single recovery-visible point.
 const auto publish_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-generation-publish-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCheckpointStore publish_checkpoints(publish_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore publish_segments(publish_root/"segments");
  FileRegionHandoffJournalManifestStore publish_manifests(publish_root/"manifests");
  FileRegionHandoffJournalCoordinationLock publish_lock(publish_root/"journal.lock");
  RegionHandoffJournalCheckpoint publish_checkpoint{71,0,{}};
  RegionHandoffJournalLogSegment publish_segment{81,0,{}};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         publish_checkpoint,publish_segment,1,publish_checkpoints,publish_segments,
         publish_manifests,publish_lock)==RegionHandoffJournalGenerationPublishResult::LockNotHeld,
        "refuse generation publication without journal-wide lock");
  check(publish_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire journal-wide lock before generation transaction");
  const auto publish_result=FileRegionHandoffJournalGenerationPublisher::publish(
      publish_checkpoint,publish_segment,1,publish_checkpoints,publish_segments,
      publish_manifests,publish_lock);
  check(publish_result==RegionHandoffJournalGenerationPublishResult::Durable,
        "publish checkpoint and segment before committing generation manifest");
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         publish_checkpoint,publish_segment,1,publish_checkpoints,publish_segments,
         publish_manifests,publish_lock)==RegionHandoffJournalGenerationPublishResult::AlreadyCurrent,
        "generation transaction retry is idempotent");
  std::vector<RegionHandoffJournalManifest> published_candidates;
  check(publish_manifests.load_candidates(published_candidates)&&
        published_candidates.size()==1&&published_candidates.front().generation==1,
        "only committed manifest makes a generation recovery-visible");
  RegionHandoffJournal published_recovery;
  check(FileRegionHandoffJournalGenerationRecovery::recover(
         published_recovery,publish_manifests,publish_checkpoints,publish_segments,
         publish_lock)==RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        published_recovery.next_sequence()==1,
        "recover generation committed by publisher");
  // An empty suffix must preserve the checkpoint's transfer state, not just
  // recover an empty journal. The checkpoint already contains sequence 1.
  RegionHandoffJournalRecord checkpointed_transfer;
  checkpointed_transfer.sequence=1;checkpointed_transfer.transfer_id=9899;
  checkpointed_transfer.region={7};checkpointed_transfer.source={10};
  checkpointed_transfer.target={20};checkpointed_transfer.source_epoch=12;
  checkpointed_transfer.event=RegionHandoffJournalEvent::Begun;
  RegionHandoffJournalRecord checkpointed_aborted_transfer;
  checkpointed_aborted_transfer.sequence=2;checkpointed_aborted_transfer.transfer_id=9900;
  checkpointed_aborted_transfer.region={7};checkpointed_aborted_transfer.source={10};
  checkpointed_aborted_transfer.target={20};checkpointed_aborted_transfer.source_epoch=12;
  checkpointed_aborted_transfer.event=RegionHandoffJournalEvent::Aborted;
  RegionHandoffJournalCheckpoint checkpoint_with_empty_suffix{
      173,2,{checkpointed_transfer,checkpointed_aborted_transfer}};
  RegionHandoffJournalLogSegment empty_recovery_suffix{183,2,{}};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         checkpoint_with_empty_suffix,empty_recovery_suffix,2,publish_checkpoints,
         publish_segments,publish_manifests,publish_lock)==
         RegionHandoffJournalGenerationPublishResult::Durable,
        "publish checkpoint with multiple transfer states and an empty suffix");
  RegionHandoffJournal recovered_empty_suffix;
  check(FileRegionHandoffJournalGenerationRecovery::recover(
         recovered_empty_suffix,publish_manifests,publish_checkpoints,publish_segments,
         publish_lock)==RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        recovered_empty_suffix.next_sequence()==3&&
        recovered_empty_suffix.transfer_count()==2&&
        !recovered_empty_suffix.recovery_required(),
        "recover all checkpoint transfer states unchanged through an empty suffix");
  const auto recovered_begun_after=recovered_empty_suffix.latest(9899,{7},{10},{20},12);
  const auto recovered_aborted_after=recovered_empty_suffix.latest(9900,{7},{10},{20},12);
  check(recovered_begun_after&&recovered_begun_after->event==RegionHandoffJournalEvent::Begun&&
        recovered_aborted_after&&recovered_aborted_after->event==RegionHandoffJournalEvent::Aborted,
        "preserve independent active and terminal transfer states in empty-suffix recovery");

  auto mismatched_segment=publish_segment;
  mismatched_segment.base_sequence=1;
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         publish_checkpoint,mismatched_segment,2,publish_checkpoints,publish_segments,
         publish_manifests,publish_lock)==RegionHandoffJournalGenerationPublishResult::InvalidGeneration,
        "reject segment whose base does not match checkpoint");
  // A structurally valid suffix can still violate the checkpoint's transfer
  // state machine. Reject it before publishing either immutable file or manifest.
  RegionHandoffJournalRecord checkpoint_begin;
  checkpoint_begin.sequence=1;checkpoint_begin.transfer_id=9901;checkpoint_begin.region={7};
  checkpoint_begin.source={10};checkpoint_begin.target={20};checkpoint_begin.source_epoch=12;
  checkpoint_begin.event=RegionHandoffJournalEvent::Begun;
  RegionHandoffJournalRecord invalid_followup=checkpoint_begin;
  invalid_followup.sequence=2;invalid_followup.event=RegionHandoffJournalEvent::Activated;
  invalid_followup.snapshot_sequence=1;invalid_followup.final_delta_sequence=1;
  RegionHandoffJournalCheckpoint semantically_valid_checkpoint{75,1,{checkpoint_begin}};
  RegionHandoffJournalLogSegment invalid_progression_segment{85,1,{invalid_followup}};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         semantically_valid_checkpoint,invalid_progression_segment,5,
         publish_checkpoints,publish_segments,publish_manifests,publish_lock)==
         RegionHandoffJournalGenerationPublishResult::InvalidGeneration&&
        !std::filesystem::exists(publish_root/"checkpoints"/"checkpoint-75.dwhc")&&
        !std::filesystem::exists(publish_root/"segments"/"log-segment-85.dwhl"),
        "reject checkpoint-relative invalid progression before generation publication");

  // A suffix can use a legal event and contiguous sequence while reusing a
  // checkpoint transfer ID with a different immutable identity. The publisher
  // must reject it through the same recovery state machine before writing files.
  RegionHandoffJournalRecord identity_conflict = checkpoint_begin;
  identity_conflict.sequence = 2;
  identity_conflict.region = {8};
  identity_conflict.event = RegionHandoffJournalEvent::SnapshotStaged;
  identity_conflict.snapshot_sequence = 1;
  RegionHandoffJournalCheckpoint identity_checkpoint{76,1,{checkpoint_begin}};
  RegionHandoffJournalLogSegment identity_segment{86,1,{identity_conflict}};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         identity_checkpoint,identity_segment,6,publish_checkpoints,publish_segments,
         publish_manifests,publish_lock)==RegionHandoffJournalGenerationPublishResult::InvalidGeneration&&
        !std::filesystem::exists(publish_root/"checkpoints"/"checkpoint-76.dwhc")&&
        !std::filesystem::exists(publish_root/"segments"/"log-segment-86.dwhl"),
        "reject checkpoint-relative transfer identity conflict before generation publication");

  // The immutable transfer identity also includes source, target and source
  // epoch. Exercise each field independently while keeping the suffix event legal.
  for (int identity_case = 0; identity_case < 3; ++identity_case) {
    RegionHandoffJournalRecord changed_identity = checkpoint_begin;
    changed_identity.sequence = 2;
    changed_identity.event = RegionHandoffJournalEvent::SnapshotStaged;
    changed_identity.snapshot_sequence = 1;
    if (identity_case == 0) changed_identity.source = {11};
    if (identity_case == 1) changed_identity.target = {21};
    if (identity_case == 2) changed_identity.source_epoch = 13;
    const std::uint64_t checkpoint_generation = 77 + static_cast<std::uint64_t>(identity_case);
    const std::uint64_t segment_generation = 87 + static_cast<std::uint64_t>(identity_case);
    RegionHandoffJournalCheckpoint identity_checkpoint{checkpoint_generation,1,{checkpoint_begin}};
    RegionHandoffJournalLogSegment identity_segment{segment_generation,1,{changed_identity}};
    check(FileRegionHandoffJournalGenerationPublisher::publish(
           identity_checkpoint,identity_segment,7 + static_cast<std::uint64_t>(identity_case),
           publish_checkpoints,publish_segments,publish_manifests,publish_lock)==
           RegionHandoffJournalGenerationPublishResult::InvalidGeneration &&
          !std::filesystem::exists(publish_root/"checkpoints"/
              ("checkpoint-"+std::to_string(checkpoint_generation)+".dwhc")) &&
          !std::filesystem::exists(publish_root/"segments"/
              ("log-segment-"+std::to_string(segment_generation)+".dwhl")),
          "reject checkpoint-relative source/target/epoch identity conflict before publication");
  }

  // Checkpoint encoding can represent UINT64_MAX, but a segment cannot use
  // it as its base because no subsequent global sequence is representable.
  // Recovery independently rejects this checkpoint before computing base + 1.
  const auto maximum_sequence = std::numeric_limits<std::uint64_t>::max();
  auto exhausted_checkpoint = checkpoint;
  exhausted_checkpoint.generation = 79;
  exhausted_checkpoint.last_global_sequence = maximum_sequence;
  exhausted_checkpoint.latest_records.front().sequence = maximum_sequence;
  RegionHandoffJournalLogSegment exhausted_segment{89,maximum_sequence,{}};
  MemoryStore exhausted_suffix;
  RegionHandoffJournal exhausted_recovery;
  check(RegionHandoffJournalCheckpointCodec::encode(exhausted_checkpoint).has_value() &&
        !RegionHandoffJournalLogSegmentCodec::encode(exhausted_segment).has_value() &&
        !exhausted_recovery.recover_from_checkpoint(exhausted_checkpoint,exhausted_suffix) &&
        exhausted_recovery.recovery_issue()==RegionHandoffJournalRecoveryIssue::InvalidCheckpoint &&
        FileRegionHandoffJournalGenerationPublisher::publish(
          exhausted_checkpoint,exhausted_segment,10,publish_checkpoints,publish_segments,
          publish_manifests,publish_lock)==RegionHandoffJournalGenerationPublishResult::InvalidGeneration &&
        !std::filesystem::exists(publish_root/"checkpoints"/"checkpoint-79.dwhc") &&
        !std::filesystem::exists(publish_root/"segments"/"log-segment-89.dwhl"),
        "reject exhausted global sequence before publishing immutable generation files");
  // UINT64_MAX - 1 is the last recoverable checkpoint base: recovery can
  // advance next_sequence to UINT64_MAX, after which append must refuse wrap.
  auto final_recoverable_checkpoint = checkpoint;
  final_recoverable_checkpoint.generation = 80;
  final_recoverable_checkpoint.last_global_sequence = maximum_sequence - 1;
  final_recoverable_checkpoint.latest_records.front().sequence = maximum_sequence - 1;
  RegionHandoffJournalLogSegment final_recoverable_segment{
      90, maximum_sequence - 1, {}};
  MemoryStore final_recoverable_suffix;
  RegionHandoffJournal final_recoverable_recovery;
  check(RegionHandoffJournalCheckpointCodec::encode(final_recoverable_checkpoint).has_value() &&
        RegionHandoffJournalLogSegmentCodec::encode(final_recoverable_segment).has_value() &&
        final_recoverable_recovery.recover_from_checkpoint(
            final_recoverable_checkpoint, final_recoverable_suffix) &&
        final_recoverable_recovery.next_sequence() == maximum_sequence,
        "recover final representable next sequence without wrapping");
  auto append_after_exhaustion = r;
  append_after_exhaustion.transfer_id = 9904;
  check(!final_recoverable_recovery.append(final_recoverable_suffix, append_after_exhaustion) &&
        final_recoverable_recovery.next_sequence() == maximum_sequence &&
        final_recoverable_recovery.transfer_count() == final_recoverable_checkpoint.latest_records.size(),
        "refuse append after final representable sequence without mutating journal");
  check(FileRegionHandoffJournalGenerationPublisher::publish(
          final_recoverable_checkpoint, final_recoverable_segment, 11,
          publish_checkpoints, publish_segments, publish_manifests, publish_lock) ==
          RegionHandoffJournalGenerationPublishResult::Durable &&
        std::filesystem::exists(publish_root / "checkpoints" / "checkpoint-80.dwhc") &&
        std::filesystem::exists(publish_root / "segments" / "log-segment-90.dwhl"),
        "publish final recoverable generation at UINT64_MAX minus one");
  RegionHandoffJournal final_generation_recovery;
  check(FileRegionHandoffJournalGenerationRecovery::recover(
          final_generation_recovery, publish_manifests, publish_checkpoints,
          publish_segments, publish_lock) ==
          RegionHandoffJournalGenerationRecoveryResult::RecoveredActive &&
        final_generation_recovery.next_sequence() == maximum_sequence &&
        !final_generation_recovery.append(final_recoverable_suffix, append_after_exhaustion),
        "recover final generation and continue refusing sequence overflow");

  // A valid active manifest is not sufficient if its immutable checkpoint
  // has been lost or corrupted. Recovery must stage it, reject it, and fall
  // back to the last fully recoverable previous generation without exposing
  // any state from the damaged active generation.
  const auto active_checkpoint_path = publish_root / "checkpoints" / "checkpoint-80.dwhc";
  std::vector<char> active_checkpoint_bytes;
  {
    std::ifstream active_checkpoint(active_checkpoint_path, std::ios::binary);
    active_checkpoint_bytes.assign(std::istreambuf_iterator<char>(active_checkpoint),
                                   std::istreambuf_iterator<char>());
  }
  check(!active_checkpoint_bytes.empty(), "read active checkpoint before fallback corruption test");
  {
    std::ofstream corrupt_active_checkpoint(active_checkpoint_path,
                                             std::ios::binary | std::ios::trunc);
    const char damaged_checkpoint[] = {'D', 'W', 'H', 'C'};
    corrupt_active_checkpoint.write(damaged_checkpoint, sizeof(damaged_checkpoint));
  }
  RegionHandoffJournal fallback_after_checkpoint_damage;
  check(FileRegionHandoffJournalGenerationRecovery::recover(
          fallback_after_checkpoint_damage, publish_manifests, publish_checkpoints,
          publish_segments, publish_lock) ==
          RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious &&
        fallback_after_checkpoint_damage.next_sequence() == 3 &&
        fallback_after_checkpoint_damage.transfer_count() == 2 &&
        !fallback_after_checkpoint_damage.recovery_required(),
        "fall back to previous complete generation when active checkpoint is corrupt");
  {
    std::ofstream restore_active_checkpoint(active_checkpoint_path,
                                             std::ios::binary | std::ios::trunc);
    restore_active_checkpoint.write(active_checkpoint_bytes.data(),
                                    static_cast<std::streamsize>(active_checkpoint_bytes.size()));
  }
  check(std::filesystem::file_size(active_checkpoint_path) == active_checkpoint_bytes.size(),
        "restore active checkpoint after fallback recovery regression");


  // Invalid generation metadata must be rejected before either immutable
  // generation file is written; otherwise a failed transaction leaks artifacts.
  RegionHandoffJournalCheckpoint checkpoint_for_zero_manifest{72,0,{}};
  RegionHandoffJournalLogSegment valid_segment_for_preflight{82,0,{}};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         checkpoint_for_zero_manifest,valid_segment_for_preflight,0,publish_checkpoints,publish_segments,
         publish_manifests,publish_lock)==RegionHandoffJournalGenerationPublishResult::InvalidGeneration&&
        !std::filesystem::exists(publish_root/"checkpoints"/"checkpoint-72.dwhc")&&
        !std::filesystem::exists(publish_root/"segments"/"log-segment-82.dwhl"),
        "reject zero manifest generation before publishing checkpoint or segment");
  RegionHandoffJournalCheckpoint invalid_checkpoint_generation{0,0,{}};
  RegionHandoffJournalLogSegment valid_segment_for_invalid_checkpoint{83,0,{}};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         invalid_checkpoint_generation,valid_segment_for_invalid_checkpoint,3,
         publish_checkpoints,publish_segments,publish_manifests,publish_lock)==
         RegionHandoffJournalGenerationPublishResult::InvalidGeneration&&
        !std::filesystem::exists(publish_root/"segments"/"log-segment-83.dwhl"),
        "reject zero checkpoint generation before publishing the valid segment");
  RegionHandoffJournalCheckpoint valid_checkpoint_for_invalid_segment{74,0,{}};
  RegionHandoffJournalLogSegment invalid_segment_generation{0,0,{}};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         valid_checkpoint_for_invalid_segment,invalid_segment_generation,4,
         publish_checkpoints,publish_segments,publish_manifests,publish_lock)==
         RegionHandoffJournalGenerationPublishResult::InvalidGeneration&&
        !std::filesystem::exists(publish_root/"checkpoints"/"checkpoint-74.dwhc"),
        "reject zero segment generation before publishing the valid checkpoint");
 }
 std::error_code publish_cleanup_error;
 std::filesystem::remove_all(publish_root,publish_cleanup_error);
 check(!publish_cleanup_error,"remove generation publication test directory");

 // Deterministic failure injection proves that the manifest alone advances the
 // recovery-visible generation, and that retries reuse already durable files.
 const auto fault_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-publisher-faults-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCheckpointStore cps(fault_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore logs(fault_root/"segments");
  FileRegionHandoffJournalManifestStore mfs(fault_root/"manifests");
  FileRegionHandoffJournalCoordinationLock fault_lock(fault_root/"journal.lock");
  check(fault_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,"acquire publisher fault-test lock");
  RegionHandoffJournalCheckpoint cp_a{91,0,{}};
  RegionHandoffJournalLogSegment log_a{101,0,{}};
  FailingCheckpointPublisher fail_cp{cps,true};
  check(FileRegionHandoffJournalGenerationPublisher::publish(cp_a,log_a,1,fail_cp,logs,mfs,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::CheckpointFailed&&
        !std::filesystem::exists(fault_root/"checkpoints"/"checkpoint-91.dwhc"),
        "checkpoint failure stops transaction before writing later stages");
  std::vector<RegionHandoffJournalManifest> candidates;
  check(!mfs.load_candidates(candidates)&&candidates.empty(),"checkpoint failure publishes no manifest");

  RegionHandoffJournalCheckpoint cp_b{92,0,{}};
  RegionHandoffJournalLogSegment log_b{102,0,{}};
  FailingLogSegmentPublisher fail_log{logs,true};
  check(FileRegionHandoffJournalGenerationPublisher::publish(cp_b,log_b,1,cps,fail_log,mfs,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::LogSegmentFailed&&
        std::filesystem::exists(fault_root/"checkpoints"/"checkpoint-92.dwhc")&&
        !std::filesystem::exists(fault_root/"segments"/"log-segment-102.dwhl"),
        "segment failure leaves at most an orphan checkpoint");
  check(!mfs.load_candidates(candidates)&&candidates.empty(),"segment failure does not advance recovery view");
  check(FileRegionHandoffJournalGenerationPublisher::publish(cp_b,log_b,1,cps,logs,mfs,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::Durable,"retry completes generation after segment failure");

  // A pre-existing immutable segment with the same generation but
  // different bytes must stop publication before the manifest commit point.
  RegionHandoffJournalRecord collision_record;
  collision_record.sequence=1;collision_record.transfer_id=9902;
  collision_record.region={7};collision_record.source={10};collision_record.target={20};
  collision_record.source_epoch=12;collision_record.event=RegionHandoffJournalEvent::Begun;
  RegionHandoffJournalLogSegment occupied_segment{105,0,{collision_record}};
  check(logs.publish(occupied_segment,fault_lock)==RegionHandoffJournalLogSegmentStoreResult::Durable,
        "seed immutable segment generation for publisher collision regression");
  RegionHandoffJournalCheckpoint cp_collision{95,0,{}};
  RegionHandoffJournalLogSegment conflicting_segment{105,0,{}};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         cp_collision,conflicting_segment,2,cps,logs,mfs,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::LogSegmentFailed&&
        std::filesystem::exists(fault_root/"checkpoints"/"checkpoint-95.dwhc"),
        "reject conflicting immutable segment after checkpoint but before manifest commit");
  check(mfs.load_candidates(candidates)&&candidates.size()==1&&candidates.front().generation==1,
        "immutable segment conflict preserves previously committed manifest");
  RegionHandoffJournal recovered_after_segment_conflict;
  check(FileRegionHandoffJournalGenerationRecovery::recover(
         recovered_after_segment_conflict,mfs,cps,logs,fault_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        recovered_after_segment_conflict.next_sequence()==1&&
        !recovered_after_segment_conflict.recovery_required(),
        "recovery remains on previous generation after immutable segment conflict");

  // A checkpoint-generation collision must stop the transaction before the
  // segment is written, just as a log-segment collision does.
  RegionHandoffJournalRecord checkpoint_collision_record=collision_record;
  checkpoint_collision_record.transfer_id=9903;
  RegionHandoffJournalCheckpoint occupied_checkpoint{106,1,{checkpoint_collision_record}};
  check(cps.publish(occupied_checkpoint,fault_lock)==RegionHandoffJournalCheckpointStoreResult::Durable,
        "seed immutable checkpoint generation for publisher collision regression");
  RegionHandoffJournalCheckpoint conflicting_checkpoint{106,0,{}};
  RegionHandoffJournalLogSegment segment_after_checkpoint_conflict{107,0,{}};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         conflicting_checkpoint,segment_after_checkpoint_conflict,2,cps,logs,mfs,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::CheckpointFailed&&
        !std::filesystem::exists(fault_root/"segments"/"log-segment-107.dwhl"),
        "reject conflicting immutable checkpoint before segment publication");
  check(mfs.load_candidates(candidates)&&candidates.size()==1&&candidates.front().generation==1,
        "immutable checkpoint conflict preserves previously committed manifest");
  RegionHandoffJournal recovered_after_checkpoint_conflict;
  check(FileRegionHandoffJournalGenerationRecovery::recover(
         recovered_after_checkpoint_conflict,mfs,cps,logs,fault_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        recovered_after_checkpoint_conflict.next_sequence()==1&&
        !recovered_after_checkpoint_conflict.recovery_required(),
        "recovery remains on previous generation after immutable checkpoint conflict");

  RegionHandoffJournalCheckpoint cp_c{93,0,{}};
  RegionHandoffJournalLogSegment log_c{103,0,{}};
  FailingManifestPublisher fail_manifest{mfs,true};
  check(FileRegionHandoffJournalGenerationPublisher::publish(cp_c,log_c,2,cps,logs,fail_manifest,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::ManifestFailed&&
        std::filesystem::exists(fault_root/"checkpoints"/"checkpoint-93.dwhc")&&
        std::filesystem::exists(fault_root/"segments"/"log-segment-103.dwhl"),
        "manifest failure leaves immutable checkpoint and segment uncommitted");
  check(mfs.load_candidates(candidates)&&candidates.size()==1&&candidates.front().generation==1,
        "manifest failure preserves previous committed generation");
  RegionHandoffJournal recovered_after_manifest_failure;
  check(FileRegionHandoffJournalGenerationRecovery::recover(
         recovered_after_manifest_failure,mfs,cps,logs,fault_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        recovered_after_manifest_failure.next_sequence()==1&&
        !recovered_after_manifest_failure.recovery_required(),
        "recovery loads the previous committed generation after failed manifest publication");


  // An ambiguous durable-write outcome must not be collapsed into an ordinary
  // stage failure: the caller must stop and run recovery before retrying.
  RegionHandoffJournalCheckpoint cp_d{94,0,{}};
  RegionHandoffJournalLogSegment log_d{104,0,{}};
  int checkpoint_calls=0, segment_calls=0, manifest_calls=0;
  FailingCheckpointPublisher ambiguous_cp{cps,false,true,&checkpoint_calls};
  FailingLogSegmentPublisher untouched_segment{logs,false,false,&segment_calls};
  FailingManifestPublisher untouched_manifest{mfs,false,false,&manifest_calls};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         cp_d,log_d,3,ambiguous_cp,untouched_segment,untouched_manifest,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::Indeterminate&&
        checkpoint_calls==1&&segment_calls==0&&manifest_calls==0,
        "ambiguous checkpoint outcome stops all later publication stages");

  checkpoint_calls=0;segment_calls=0;manifest_calls=0;
  FailingCheckpointPublisher completed_checkpoint{cps,false,false,&checkpoint_calls};
  FailingLogSegmentPublisher ambiguous_log{logs,false,true,&segment_calls};
  FailingManifestPublisher untouched_manifest_after_segment{mfs,false,false,&manifest_calls};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         cp_d,log_d,3,completed_checkpoint,ambiguous_log,untouched_manifest_after_segment,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::Indeterminate&&
        checkpoint_calls==1&&segment_calls==1&&manifest_calls==0,
        "ambiguous segment outcome stops manifest publication");

  checkpoint_calls=0;segment_calls=0;manifest_calls=0;
  FailingCheckpointPublisher completed_checkpoint_for_manifest{cps,false,false,&checkpoint_calls};
  FailingLogSegmentPublisher completed_segment{logs,false,false,&segment_calls};
  FailingManifestPublisher ambiguous_manifest{mfs,false,true,&manifest_calls};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         cp_d,log_d,3,completed_checkpoint_for_manifest,completed_segment,ambiguous_manifest,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::Indeterminate&&
        checkpoint_calls==1&&segment_calls==1&&manifest_calls==1,
        "ambiguous manifest outcome is propagated after immutable files are prepared");

  check(FileRegionHandoffJournalGenerationPublisher::publish(cp_d,log_d,3,cps,logs,mfs,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::Durable,
        "retry commits the exact transaction after an indeterminate pre-commit manifest result");
  check(mfs.load_candidates(candidates)&&candidates.size()==2&&candidates.front().generation==3,
        "successful exact retry advances active manifest");
  RegionHandoffJournal recovered_after_retry;
  check(FileRegionHandoffJournalGenerationRecovery::recover(
         recovered_after_retry,mfs,cps,logs,fault_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        recovered_after_retry.next_sequence()==1&&
        !recovered_after_retry.recovery_required(),
        "recovery loads the new generation after manifest retry commits");

  // A stale manifest generation must not replace the active generation even
  // when its immutable checkpoint and segment files are successfully prepared.
  RegionHandoffJournalCheckpoint stale_checkpoint{96,0,{}};
  RegionHandoffJournalLogSegment stale_segment{106,0,{}};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         stale_checkpoint,stale_segment,2,cps,logs,mfs,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::ManifestFailed&&
        std::filesystem::exists(fault_root/"checkpoints"/"checkpoint-96.dwhc")&&
        std::filesystem::exists(fault_root/"segments"/"log-segment-106.dwhl"),
        "reject stale manifest generation after preparing immutable files");
  check(mfs.load_candidates(candidates)&&candidates.size()==2&&candidates.front().generation==3,
        "stale publisher rejection preserves the generation committed by exact retry");
  RegionHandoffJournal recovered_after_stale_publish;
  check(FileRegionHandoffJournalGenerationRecovery::recover(
         recovered_after_stale_publish,mfs,cps,logs,fault_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        recovered_after_stale_publish.next_sequence()==1&&
        !recovered_after_stale_publish.recovery_required(),
        "recovery ignores orphan files from stale manifest publication");

  // Simulate a lost acknowledgement after the active manifest was durably
  // replaced. Recovery must discover the committed generation, and retrying
  // the exact transaction must be idempotent rather than advancing it again.
  RegionHandoffJournalCheckpoint ack_checkpoint{97,0,{}};
  RegionHandoffJournalLogSegment ack_segment{107,0,{}};
  CommitThenIndeterminateManifestPublisher lost_manifest_ack{mfs};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         ack_checkpoint,ack_segment,4,cps,logs,lost_manifest_ack,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::Indeterminate,
        "propagate lost manifest acknowledgement as indeterminate");
  check(mfs.load_candidates(candidates)&&candidates.size()==2&&
        candidates.front().generation==4,
        "manifest committed despite lost publication acknowledgement");
  RegionHandoffJournal recovered_after_lost_ack;
  check(FileRegionHandoffJournalGenerationRecovery::recover(
         recovered_after_lost_ack,mfs,cps,logs,fault_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        recovered_after_lost_ack.next_sequence()==1&&
        !recovered_after_lost_ack.recovery_required(),
        "recovery discovers generation committed before acknowledgement loss");
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         ack_checkpoint,ack_segment,4,cps,logs,mfs,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::AlreadyCurrent,
        "retry after lost acknowledgement recognizes already committed generation");
  check(mfs.load_candidates(candidates)&&candidates.size()==2&&
        candidates.front().generation==4,
        "idempotent retry preserves the committed active manifest");

  // Immutable checkpoint bytes may reach stable storage while the caller
  // receives an indeterminate result. Retrying must accept the identical file.
  RegionHandoffJournalCheckpoint checkpoint_ack{98,0,{}};
  RegionHandoffJournalLogSegment segment_after_checkpoint_ack{108,0,{}};
  CommitThenIndeterminateCheckpointPublisher lost_checkpoint_ack{cps};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         checkpoint_ack,segment_after_checkpoint_ack,5,lost_checkpoint_ack,logs,mfs,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::Indeterminate&&
        std::filesystem::exists(fault_root/"checkpoints"/"checkpoint-98.dwhc")&&
        !std::filesystem::exists(fault_root/"segments"/"log-segment-108.dwhl"),
        "stop after checkpoint commit with lost acknowledgement");
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         checkpoint_ack,segment_after_checkpoint_ack,5,cps,logs,mfs,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::Durable,
        "retry resumes after immutable checkpoint was already committed");
  RegionHandoffJournal recovered_after_checkpoint_ack;
  check(FileRegionHandoffJournalGenerationRecovery::recover(
         recovered_after_checkpoint_ack,mfs,cps,logs,fault_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        recovered_after_checkpoint_ack.next_sequence()==1&&
        !recovered_after_checkpoint_ack.recovery_required(),
        "recover generation after checkpoint acknowledgement loss");

  // Apply the same lost-acknowledgement boundary to the immutable log segment.
  RegionHandoffJournalCheckpoint segment_ack_checkpoint{99,0,{}};
  RegionHandoffJournalLogSegment segment_ack_value{109,0,{}};
  CommitThenIndeterminateLogSegmentPublisher lost_segment_ack{logs};
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         segment_ack_checkpoint,segment_ack_value,6,cps,lost_segment_ack,mfs,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::Indeterminate&&
        std::filesystem::exists(fault_root/"checkpoints"/"checkpoint-99.dwhc")&&
        std::filesystem::exists(fault_root/"segments"/"log-segment-109.dwhl"),
        "stop after segment commit with lost acknowledgement");
  check(mfs.load_candidates(candidates)&&candidates.front().generation==5,
        "lost segment acknowledgement does not advance active manifest");
  check(FileRegionHandoffJournalGenerationPublisher::publish(
         segment_ack_checkpoint,segment_ack_value,6,cps,logs,mfs,fault_lock)==
        RegionHandoffJournalGenerationPublishResult::Durable,
        "retry resumes after immutable segment was already committed");
  RegionHandoffJournal recovered_after_segment_ack;
  check(FileRegionHandoffJournalGenerationRecovery::recover(
         recovered_after_segment_ack,mfs,cps,logs,fault_lock)==
        RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
        recovered_after_segment_ack.next_sequence()==1&&
        !recovered_after_segment_ack.recovery_required(),
        "recover generation after log-segment acknowledgement loss");

 }
 std::error_code fault_cleanup_error;
 std::filesystem::remove_all(fault_root,fault_cleanup_error);
 check(!fault_cleanup_error,"remove publisher fault-injection directory");


 // Manifest-driven generation recovery: validate the entire generation before
 // replacing live state, and fall back from an incomplete active candidate.
 const auto generation_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-generation-recovery-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCheckpointStore generation_checkpoints(generation_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore generation_segments(generation_root/"segments");
  FileRegionHandoffJournalManifestStore generation_manifests(generation_root/"manifests");
  FileRegionHandoffJournalCoordinationLock generation_lock(generation_root/"journal.lock");
  check(generation_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire journal lock before generation manifest publication");
  auto generation_checkpoint=checkpoint;generation_checkpoint.generation=31;
  auto generation_segment=segment;generation_segment.generation=41;
  generation_segment.base_sequence=generation_checkpoint.last_global_sequence;
  generation_segment.records.front().sequence=generation_segment.base_sequence+1;
  auto cp_bytes=RegionHandoffJournalCheckpointCodec::encode(generation_checkpoint);
  auto log_bytes=RegionHandoffJournalLogSegmentCodec::encode(generation_segment);
  check(cp_bytes&&log_bytes,"encode recovery generation checkpoint and suffix");
  if(cp_bytes&&log_bytes){
   check(generation_checkpoints.publish(generation_checkpoint,generation_lock)==RegionHandoffJournalCheckpointStoreResult::Durable,
         "publish recovery checkpoint generation");
   check(generation_segments.publish(generation_segment,generation_lock)==RegionHandoffJournalLogSegmentStoreResult::Durable,
         "publish recovery log generation");
   RegionHandoffJournalManifest good{1,31,41,generation_checkpoint.last_global_sequence,
    region_handoff_journal_detail::checksum(*cp_bytes),
    RegionHandoffJournalLogSegmentCodec::digest(*log_bytes)};
   check(generation_manifests.publish(good,generation_lock)==RegionHandoffJournalManifestStoreResult::Durable,
         "publish recoverable generation manifest");

   // Directory-backed GC planning enumerates canonical immutable files, protects
   // manifest references, and rejects suspicious candidate names before returning a plan.
   touch(generation_root/"checkpoints"/"checkpoint-99.dwhc");
   touch(generation_root/"segments"/"log-segment-99.dwhl");
   RegionHandoffJournalGenerationGcPlan directory_gc_plan;
   const auto directory_gc_result=FileRegionHandoffJournalGenerationGarbageCollection::plan_from_directories(
    generation_root/"checkpoints",generation_root/"segments",8,generation_manifests,
    generation_checkpoints,generation_segments,generation_lock,directory_gc_plan);
   check(directory_gc_result==RegionHandoffJournalGenerationGcPlanResult::Ready&&
         directory_gc_plan.obsolete_checkpoint_generations==std::vector<std::uint64_t>({99})&&
         directory_gc_plan.obsolete_log_segment_generations==std::vector<std::uint64_t>({99}),
         "directory-backed GC planner protects active generation and returns sorted orphan candidates");
   touch(generation_root/"checkpoints"/"checkpoint-invalid.dwhc");
   directory_gc_plan.obsolete_checkpoint_generations={777};
   const auto invalid_directory_gc=FileRegionHandoffJournalGenerationGarbageCollection::plan_from_directories(
    generation_root/"checkpoints",generation_root/"segments",8,generation_manifests,
    generation_checkpoints,generation_segments,generation_lock,directory_gc_plan);
   check(invalid_directory_gc==RegionHandoffJournalGenerationGcPlanResult::InvalidInventory&&
         directory_gc_plan.obsolete_checkpoint_generations.empty()&&
         directory_gc_plan.obsolete_log_segment_generations.empty(),
         "directory-backed GC planner fails closed and clears plan on malformed candidate");
   std::filesystem::remove(generation_root/"checkpoints"/"checkpoint-invalid.dwhc");
   std::filesystem::remove(generation_root/"checkpoints"/"checkpoint-99.dwhc");
   std::filesystem::remove(generation_root/"segments"/"log-segment-99.dwhl");
   touch(generation_root/"checkpoints"/"checkpoint-100.dwhc");
   touch(generation_root/"segments"/"log-segment-100.dwhl");
   RegionHandoffJournalGenerationGcPlan collected_plan;
   const auto collection_result=FileRegionHandoffJournalGenerationGarbageCollection::collect_from_directories(
    generation_root/"checkpoints",generation_root/"segments",8,generation_manifests,
    generation_checkpoints,generation_segments,generation_lock,&collected_plan);
   check(collection_result==RegionHandoffJournalGenerationGcPlanResult::Collected&&
         !std::filesystem::exists(generation_root/"checkpoints"/"checkpoint-100.dwhc")&&
         !std::filesystem::exists(generation_root/"segments"/"log-segment-100.dwhl")&&
         collected_plan.obsolete_checkpoint_generations==std::vector<std::uint64_t>({100})&&
         collected_plan.obsolete_log_segment_generations==std::vector<std::uint64_t>({100}),
         "journal generation GC deletes only unreferenced immutable candidates and confirms durability");

   // After rotation, both active and previous manifests retain their immutable
   // files. Only a third, unreferenced generation may be collected.
   auto next_checkpoint=generation_checkpoint;
   next_checkpoint.generation=32;
   auto next_segment=generation_segment;
   next_segment.generation=42;
   const auto next_checkpoint_bytes=RegionHandoffJournalCheckpointCodec::encode(next_checkpoint);
   const auto next_segment_bytes=RegionHandoffJournalLogSegmentCodec::encode(next_segment);
   check(next_checkpoint_bytes&&next_segment_bytes,
         "encode next valid generation for active/previous retention test");
   if(next_checkpoint_bytes&&next_segment_bytes){
    check(generation_checkpoints.publish(next_checkpoint,generation_lock)==
           RegionHandoffJournalCheckpointStoreResult::Durable&&
          generation_segments.publish(next_segment,generation_lock)==
           RegionHandoffJournalLogSegmentStoreResult::Durable,
          "publish immutable files for next retained generation");
    RegionHandoffJournalManifest next_manifest{2,32,42,next_checkpoint.last_global_sequence,
     region_handoff_journal_detail::checksum(*next_checkpoint_bytes),
     RegionHandoffJournalLogSegmentCodec::digest(*next_segment_bytes)};
    check(generation_manifests.publish(next_manifest,generation_lock)==
           RegionHandoffJournalManifestStoreResult::Durable,
          "rotate manifests and retain prior generation");
    touch(generation_root/"checkpoints"/"checkpoint-103.dwhc");
    touch(generation_root/"segments"/"log-segment-103.dwhl");
    RegionHandoffJournalGenerationGcPlan retained_plan;
    const auto retained_result=FileRegionHandoffJournalGenerationGarbageCollection::collect_from_directories(
     generation_root/"checkpoints",generation_root/"segments",8,generation_manifests,
     generation_checkpoints,generation_segments,generation_lock,&retained_plan);
    check(retained_result==RegionHandoffJournalGenerationGcPlanResult::Collected&&
          std::filesystem::exists(generation_root/"checkpoints"/"checkpoint-31.dwhc")&&
          std::filesystem::exists(generation_root/"segments"/"log-segment-41.dwhl")&&
          std::filesystem::exists(generation_root/"checkpoints"/"checkpoint-32.dwhc")&&
          std::filesystem::exists(generation_root/"segments"/"log-segment-42.dwhl")&&
          !std::filesystem::exists(generation_root/"checkpoints"/"checkpoint-103.dwhc")&&
          !std::filesystem::exists(generation_root/"segments"/"log-segment-103.dwhl"),
          "GC preserves both active and previous generations while collecting only an unreferenced generation");
   }
   // A partial GC pass may remove an orphan before a later deletion becomes
   // indeterminate. A restart must still recover from the retained manifests.
   {
    const auto partial_checkpoint=generation_root/"checkpoints"/"checkpoint-107.dwhc";
    const auto partial_segment=generation_root/"segments"/"log-segment-108.dwhl";
    touch(partial_checkpoint);
    touch(partial_segment);
    RegionHandoffJournalGenerationGcPlan partial_plan;
    partial_plan.obsolete_checkpoint_generations={107};
    partial_plan.obsolete_log_segment_generations={108};
    int delete_attempts=0;
    const auto partial_result=region_handoff_journal_generation_gc_detail::collect_candidates(
     partial_plan,generation_root/"checkpoints",generation_root/"segments",
     [&](const std::filesystem::path& directory,std::uint64_t generation,bool is_checkpoint) {
      ++delete_attempts;
      if(delete_attempts==2)return false;
      const auto filename=is_checkpoint
       ? "checkpoint-"+std::to_string(generation)+".dwhc"
       : "log-segment-"+std::to_string(generation)+".dwhl";
      std::error_code remove_error;
      return std::filesystem::remove(directory/filename,remove_error)&&!remove_error;
     },nullptr);
    RegionHandoffJournal after_partial_gc;
    const auto recovery_after_partial_gc=FileRegionHandoffJournalGenerationRecovery::recover(
     after_partial_gc,generation_manifests,generation_checkpoints,generation_segments,generation_lock);
    const auto& retained_record=generation_segment.records.front();
    check(partial_result==RegionHandoffJournalGenerationGcPlanResult::Indeterminate&&
          delete_attempts==2&&!std::filesystem::exists(partial_checkpoint)&&
          std::filesystem::exists(partial_segment)&&
          recovery_after_partial_gc==RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
          after_partial_gc.latest(retained_record.transfer_id,retained_record.region,
           retained_record.source,retained_record.target,retained_record.source_epoch).has_value(),
          "restart recovers retained journal after partial GC deletion becomes indeterminate");
    std::error_code partial_cleanup_error;
    std::filesystem::remove(partial_segment,partial_cleanup_error);
    check(!partial_cleanup_error,"remove remaining partial GC fixture");
   }

   // If the active checkpoint is damaged after GC, the retained previous
   // generation must remain a usable restart fallback.
   {
    RegionHandoffJournalCheckpoint active_checkpoint_after_gc;
    check(generation_checkpoints.load_result(32,active_checkpoint_after_gc)==
           FileRegionHandoffJournalLoadResult::Loaded,
          "load active checkpoint before previous-generation fallback test");
    const auto active_checkpoint_bytes=RegionHandoffJournalCheckpointCodec::encode(
     active_checkpoint_after_gc);
    check(active_checkpoint_bytes.has_value(),
          "encode active checkpoint before previous-generation fallback test");
    if(active_checkpoint_bytes){
     const auto active_checkpoint_path=generation_root/"checkpoints"/"checkpoint-32.dwhc";
     {
      std::ofstream corrupt_active(active_checkpoint_path,std::ios::binary|std::ios::trunc);
      const char damage[]={'D','W','H','C'};
      corrupt_active.write(damage,sizeof(damage));
     }
     RegionHandoffJournal after_active_corruption;
     const auto fallback_result=FileRegionHandoffJournalGenerationRecovery::recover(
      after_active_corruption,generation_manifests,generation_checkpoints,
      generation_segments,generation_lock);
     const auto& fallback_record=generation_segment.records.front();
     check(fallback_result==RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious&&
           after_active_corruption.latest(fallback_record.transfer_id,fallback_record.region,
            fallback_record.source,fallback_record.target,fallback_record.source_epoch).has_value(),
           "restart falls back to the GC-retained previous generation when active checkpoint is corrupt");
     {
      std::ofstream restore_active(active_checkpoint_path,std::ios::binary|std::ios::trunc);
      restore_active.write(reinterpret_cast<const char*>(active_checkpoint_bytes->data()),
                           static_cast<std::streamsize>(active_checkpoint_bytes->size()));
     }
    }
   }

#ifndef _WIN32
   // An unreadable active checkpoint is an I/O ambiguity, not corruption:
   // recovery must not silently fall back to the previous generation.
   {
    const auto active_checkpoint_path=generation_root/"checkpoints"/"checkpoint-32.dwhc";
    const auto active_checkpoint_bytes_path=generation_root/"checkpoints"/"checkpoint-32.saved";
    std::error_code rename_error;
    std::filesystem::rename(active_checkpoint_path,active_checkpoint_bytes_path,rename_error);
    check(!rename_error,"stage active checkpoint before I/O ambiguity test");
    if(!rename_error){
     std::error_code symlink_error;
     std::filesystem::create_symlink(
      generation_root/"checkpoints"/"checkpoint-31.dwhc",active_checkpoint_path,symlink_error);
     check(!symlink_error,"create unreadable active checkpoint link for I/O ambiguity test");
     if(!symlink_error){
      RegionHandoffJournal after_checkpoint_io_error;
      const auto io_result=FileRegionHandoffJournalGenerationRecovery::recover(
       after_checkpoint_io_error,generation_manifests,generation_checkpoints,
       generation_segments,generation_lock);
      check(io_result==RegionHandoffJournalGenerationRecoveryResult::Indeterminate,
            "restart fails closed on active checkpoint I/O error instead of falling back");
      std::error_code remove_link_error;
      std::filesystem::remove(active_checkpoint_path,remove_link_error);
      check(!remove_link_error,"remove active checkpoint I/O test link");
     }
     std::error_code restore_error;
     std::filesystem::rename(active_checkpoint_bytes_path,active_checkpoint_path,restore_error);
     check(!restore_error,"restore active checkpoint after I/O ambiguity test");
    }
   }
#endif

#ifndef _WIN32
   // An unreadable active sealed segment is an I/O ambiguity, not corruption:
   // recovery must not silently fall back to the previous generation.
   {
    const auto active_segment_path=generation_root/"segments"/"log-segment-42.dwhl";
    const auto saved_segment_path=generation_root/"segments"/"log-segment-42.saved";
    const auto previous_segment_path=generation_root/"segments"/"log-segment-41.dwhl";
    std::error_code rename_error;
    std::filesystem::rename(active_segment_path,saved_segment_path,rename_error);
    check(!rename_error,"stage active sealed segment before I/O ambiguity test");
    if(!rename_error){
     std::error_code symlink_error;
     std::filesystem::create_symlink(previous_segment_path,active_segment_path,symlink_error);
     check(!symlink_error,"create unreadable active sealed segment link for I/O ambiguity test");
     if(!symlink_error){
      RegionHandoffJournal after_segment_io_error;
      const auto io_result=FileRegionHandoffJournalGenerationRecovery::recover(
       after_segment_io_error,generation_manifests,generation_checkpoints,
       generation_segments,generation_lock);
      check(io_result==RegionHandoffJournalGenerationRecoveryResult::Indeterminate,
            "restart fails closed on active sealed segment I/O error instead of falling back");
      std::error_code remove_link_error;
      std::filesystem::remove(active_segment_path,remove_link_error);
      check(!remove_link_error,"remove active sealed segment I/O test link");
     }
     std::error_code restore_error;
     std::filesystem::rename(saved_segment_path,active_segment_path,restore_error);
     check(!restore_error,"restore active sealed segment after I/O ambiguity test");
    }
   }
#endif

#ifndef _WIN32
   // An unreadable active manifest is an I/O ambiguity, not corruption:
   // recovery must not silently use the previous manifest.
   {
    const auto active_manifest_path=generation_root/"manifests"/"manifest.active.dwhm";
    const auto saved_manifest_path=generation_root/"manifests"/"manifest.active.saved";
    const auto previous_manifest_path=generation_root/"manifests"/"manifest.previous.dwhm";
    std::error_code rename_error;
    std::filesystem::rename(active_manifest_path,saved_manifest_path,rename_error);
    check(!rename_error,"stage active manifest before I/O ambiguity test");
    if(!rename_error){
     std::error_code symlink_error;
     std::filesystem::create_symlink(previous_manifest_path,active_manifest_path,symlink_error);
     check(!symlink_error,"create unreadable active manifest link for I/O ambiguity test");
     if(!symlink_error){
      RegionHandoffJournal after_manifest_io_error;
      const auto io_result=FileRegionHandoffJournalGenerationRecovery::recover(
       after_manifest_io_error,generation_manifests,generation_checkpoints,
       generation_segments,generation_lock);
      check(io_result==RegionHandoffJournalGenerationRecoveryResult::Indeterminate,
            "restart fails closed on active manifest I/O error instead of using previous");
      std::error_code remove_link_error;
      std::filesystem::remove(active_manifest_path,remove_link_error);
      check(!remove_link_error,"remove active manifest I/O test link");
     }
     std::error_code restore_error;
     std::filesystem::rename(saved_manifest_path,active_manifest_path,restore_error);
     check(!restore_error,"restore active manifest after I/O ambiguity test");
    }
   }
#endif

   // Unsafe filesystem entries must abort the complete inventory before any orphan is deleted.
   {
    const auto unsafe_target=generation_root/"outside-checkpoint-target";
    const auto unsafe_link=generation_root/"checkpoints"/"checkpoint-104.dwhc";
    const auto untouched_orphan=generation_root/"checkpoints"/"checkpoint-105.dwhc";
    touch(unsafe_target);
    touch(untouched_orphan);
#ifdef _WIN32
    const bool unsafe_link_created=CreateSymbolicLinkW(
     unsafe_link.c_str(),unsafe_target.c_str(),SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)!=0;
#else
    std::error_code unsafe_link_error;
    std::filesystem::create_symlink(unsafe_target,unsafe_link,unsafe_link_error);
    const bool unsafe_link_created=!unsafe_link_error;
#endif
    if(unsafe_link_created) {
     RegionHandoffJournalGenerationGcPlan unsafe_plan;
     const auto unsafe_result=FileRegionHandoffJournalGenerationGarbageCollection::collect_from_directories(
      generation_root/"checkpoints",generation_root/"segments",8,generation_manifests,
      generation_checkpoints,generation_segments,generation_lock,&unsafe_plan);
     check(unsafe_result==RegionHandoffJournalGenerationGcPlanResult::InvalidInventory&&
           std::filesystem::exists(untouched_orphan)&&
           unsafe_plan.obsolete_checkpoint_generations.empty()&&
           unsafe_plan.obsolete_log_segment_generations.empty(),
           "GC rejects symlink candidate before deleting any regular orphan");
     std::error_code unsafe_remove_error;
     std::filesystem::remove(unsafe_link,unsafe_remove_error);
     check(!unsafe_remove_error,"remove unsafe GC symlink fixture");
    }
    std::error_code unsafe_cleanup_error;
    std::filesystem::remove(unsafe_target,unsafe_cleanup_error);
    if(!unsafe_cleanup_error)std::filesystem::remove(untouched_orphan,unsafe_cleanup_error);
    check(!unsafe_cleanup_error,"remove unsafe GC inventory fixtures");
   }

   // A hard-linked orphan may share data with a path outside the generation directory.
   // GC must remove only the in-directory name and preserve the external name and bytes.
   {
    const auto external_target=generation_root/"outside-hardlink-target";
    const auto generation_link=generation_root/"checkpoints"/"checkpoint-106.dwhc";
    { std::ofstream output(external_target,std::ios::binary); output<<"external data must survive GC"; }
#ifdef _WIN32
    const bool hardlink_created=CreateHardLinkW(generation_link.c_str(),external_target.c_str(),nullptr)!=0;
#else
    std::error_code hardlink_error;
    std::filesystem::create_hard_link(external_target,generation_link,hardlink_error);
    const bool hardlink_created=!hardlink_error;
#endif
    if(hardlink_created) {
     RegionHandoffJournalGenerationGcPlan hardlink_plan;
     const auto hardlink_result=FileRegionHandoffJournalGenerationGarbageCollection::collect_from_directories(
      generation_root/"checkpoints",generation_root/"segments",8,generation_manifests,
      generation_checkpoints,generation_segments,generation_lock,&hardlink_plan);
     std::ifstream external_input(external_target,std::ios::binary);
     const std::string external_contents((std::istreambuf_iterator<char>(external_input)),
                                         std::istreambuf_iterator<char>());
     check(hardlink_result==RegionHandoffJournalGenerationGcPlanResult::Collected&&
           !std::filesystem::exists(generation_link)&&std::filesystem::exists(external_target)&&
           external_contents=="external data must survive GC",
           "GC removes only the generation hardlink while preserving external target data");
    }
    std::error_code hardlink_cleanup_error;
    std::filesystem::remove(generation_link,hardlink_cleanup_error);
    hardlink_cleanup_error.clear();
    std::filesystem::remove(external_target,hardlink_cleanup_error);
    check(!hardlink_cleanup_error,"remove hardlink GC regression fixture");
   }

   auto broken=good;broken.generation=3;broken.log_generation=43;
   check(generation_manifests.publish(broken,generation_lock)==RegionHandoffJournalManifestStoreResult::Durable,
         "publish active manifest with missing segment");

   // Destructive GC must validate every retained generation before deleting
   // even a single orphan candidate. A broken active reference aborts the pass.
   const auto protected_failure_checkpoint=generation_root/"checkpoints"/"checkpoint-102.dwhc";
   const auto protected_failure_segment=generation_root/"segments"/"log-segment-102.dwhl";
   touch(protected_failure_checkpoint);
   touch(protected_failure_segment);
   RegionHandoffJournalGenerationGcPlan rejected_collection_plan;
   const auto rejected_collection=FileRegionHandoffJournalGenerationGarbageCollection::collect_from_directories(
    generation_root/"checkpoints",generation_root/"segments",8,generation_manifests,
    generation_checkpoints,generation_segments,generation_lock,&rejected_collection_plan);
   check(rejected_collection==RegionHandoffJournalGenerationGcPlanResult::InvalidRetainedGeneration&&
         std::filesystem::exists(protected_failure_checkpoint)&&
         std::filesystem::exists(protected_failure_segment)&&
         rejected_collection_plan.obsolete_checkpoint_generations.empty()&&
         rejected_collection_plan.obsolete_log_segment_generations.empty(),
         "GC aborts before deletion when an active manifest references a missing immutable segment");
   std::filesystem::remove(protected_failure_checkpoint);
   std::filesystem::remove(protected_failure_segment);

   // A present but unreadable active manifest must stop recovery rather than
   // being silently skipped in favor of the previous committed generation.
   const auto active_manifest_path=generation_root/"manifests"/"manifest.active.dwhm";
   const auto broken_manifest_bytes=RegionHandoffJournalManifestCodec::encode(broken);
   std::error_code manifest_io_error;
   std::filesystem::remove(active_manifest_path,manifest_io_error);
   manifest_io_error.clear();
   std::filesystem::create_directory(active_manifest_path,manifest_io_error);
   check(!manifest_io_error,"replace active manifest with unreadable directory fixture");
   if(!manifest_io_error){
    RegionHandoffJournal io_manifest_sentinel;
    MemoryStore io_manifest_store;
    auto io_manifest_record=r;io_manifest_record.transfer_id=9901;
    check(io_manifest_sentinel.append(io_manifest_store,io_manifest_record),
          "seed journal before ambiguous manifest read");
    const auto io_manifest_result=FileRegionHandoffJournalGenerationRecovery::recover(
     io_manifest_sentinel,generation_manifests,generation_checkpoints,generation_segments,
     generation_lock);
    check(io_manifest_result==RegionHandoffJournalGenerationRecoveryResult::Indeterminate&&
          io_manifest_sentinel.transfer_count()==1&&
          io_manifest_sentinel.latest(9901,{7},{10},{20},12).has_value(),
          "do not fall back when active manifest read fails with I/O error");
    std::vector<RegionHandoffJournalManifest> active_io_candidates{good};
    std::size_t active_io_candidate_count=1;
    const auto active_io_candidates_result=generation_manifests.load_candidates_result(
     active_io_candidates,&active_io_candidate_count);
    check(active_io_candidates_result==FileRegionHandoffJournalLoadResult::IoError&&
          active_io_candidates.empty()&&active_io_candidate_count==0,
          "clear manifest candidates and active count when active manifest read is ambiguous");
    std::filesystem::remove_all(active_manifest_path,manifest_io_error);
    manifest_io_error.clear();
    if(broken_manifest_bytes){
     std::ofstream restore(active_manifest_path,std::ios::binary|std::ios::trunc);
     restore.write(reinterpret_cast<const char*>(broken_manifest_bytes->data()),
                   static_cast<std::streamsize>(broken_manifest_bytes->size()));
    }
   }
   // A valid active manifest must not hide an ambiguous read of the
   // previous manifest. Candidate enumeration is all-or-nothing on I/O errors.
   const auto previous_manifest_path=generation_root/"manifests"/"manifest.previous.dwhm";
   const auto good_manifest_bytes=RegionHandoffJournalManifestCodec::encode(good);
   check(good_manifest_bytes.has_value(),"encode valid active manifest for ambiguous previous-manifest fixture");
   if(good_manifest_bytes){
    {
     std::ofstream restore_active_manifest(active_manifest_path,std::ios::binary|std::ios::trunc);
     restore_active_manifest.write(reinterpret_cast<const char*>(good_manifest_bytes->data()),
                                   static_cast<std::streamsize>(good_manifest_bytes->size()));
     check(static_cast<bool>(restore_active_manifest),"write valid active manifest before ambiguous previous read");
    }
    std::error_code remove_previous_manifest_error;
    std::filesystem::remove(previous_manifest_path,remove_previous_manifest_error);
    check(!remove_previous_manifest_error,"remove previous manifest before ambiguous-read fixture");
    std::error_code create_previous_manifest_directory_error;
    std::filesystem::create_directory(previous_manifest_path,create_previous_manifest_directory_error);
    check(!create_previous_manifest_directory_error,"create previous manifest directory for ambiguous-read fixture");
    if(!create_previous_manifest_directory_error){
     RegionHandoffJournal ambiguous_previous_manifest_sentinel;
     MemoryStore ambiguous_previous_manifest_store;
     auto ambiguous_previous_manifest_record=r;ambiguous_previous_manifest_record.transfer_id=9922;
     check(ambiguous_previous_manifest_sentinel.append(ambiguous_previous_manifest_store,
                                                        ambiguous_previous_manifest_record),
           "seed live journal before ambiguous previous-manifest recovery");
     std::vector<RegionHandoffJournalManifest> ambiguous_candidates{good};
     std::size_t ambiguous_active_count=1;
     const auto ambiguous_candidates_result=generation_manifests.load_candidates_result(
      ambiguous_candidates,&ambiguous_active_count);
     check(ambiguous_candidates_result==FileRegionHandoffJournalLoadResult::IoError&&
           ambiguous_candidates.empty()&&ambiguous_active_count==0,
           "clear partial manifest candidates and active count on ambiguous previous-manifest read");
     const auto ambiguous_previous_manifest_result=FileRegionHandoffJournalGenerationRecovery::recover(
      ambiguous_previous_manifest_sentinel,generation_manifests,generation_checkpoints,
      generation_segments,generation_lock);
     check(ambiguous_previous_manifest_result==RegionHandoffJournalGenerationRecoveryResult::Indeterminate&&
           ambiguous_previous_manifest_sentinel.transfer_count()==1&&
           ambiguous_previous_manifest_sentinel.latest(9922,{7},{10},{20},12).has_value(),
           "report indeterminate when previous manifest read is ambiguous despite valid active manifest");
     std::error_code remove_previous_manifest_directory_error;
     std::filesystem::remove_all(previous_manifest_path,remove_previous_manifest_directory_error);
     check(!remove_previous_manifest_directory_error,"remove ambiguous previous manifest directory fixture");
    }
    {
     std::ofstream restore_previous_manifest(previous_manifest_path,std::ios::binary|std::ios::trunc);
     restore_previous_manifest.write(reinterpret_cast<const char*>(good_manifest_bytes->data()),
                                     static_cast<std::streamsize>(good_manifest_bytes->size()));
     check(static_cast<bool>(restore_previous_manifest),"restore previous manifest after ambiguous-read fixture");
    }
    {
     std::ofstream restore_active_manifest(active_manifest_path,std::ios::binary|std::ios::trunc);
     restore_active_manifest.write(reinterpret_cast<const char*>(broken_manifest_bytes->data()),
                                   static_cast<std::streamsize>(broken_manifest_bytes->size()));
     check(static_cast<bool>(restore_active_manifest),"restore active manifest after ambiguous previous-read fixture");
    }
   }
   RegionHandoffJournal recovered_generation;
   generation_lock.unlock();
   check(FileRegionHandoffJournalGenerationRecovery::recover(
          recovered_generation,generation_manifests,generation_checkpoints,generation_segments,
          generation_lock)==RegionHandoffJournalGenerationRecoveryResult::LockNotHeld,
         "refuse generation recovery without the journal-wide coordination lock");
   check(generation_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
         "acquire journal-wide lock before generation recovery");
   const auto result=FileRegionHandoffJournalGenerationRecovery::recover(
    recovered_generation,generation_manifests,generation_checkpoints,generation_segments,
    generation_lock);
   check(result==RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious&&
         !recovered_generation.recovery_required()&&
         recovered_generation.next_sequence()==generation_checkpoint.last_global_sequence+2&&
         recovered_generation.latest(9002,{7},{10},{20},12).has_value(),
         "recover previous complete generation and replay suffix");
   RegionHandoffJournal sentinel;
   MemoryStore sentinel_store;
   auto sentinel_record=r;sentinel_record.transfer_id=9900;
   check(sentinel.append(sentinel_store,sentinel_record),"seed live journal before failed recovery");
   auto broken_again=broken;broken_again.generation=4;broken_again.checkpoint_digest^=1;
   check(generation_manifests.publish(broken_again,generation_lock)==RegionHandoffJournalManifestStoreResult::Durable,
         "publish active manifest with invalid checkpoint digest");
   const auto failed=FileRegionHandoffJournalGenerationRecovery::recover(
    sentinel,generation_manifests,generation_checkpoints,generation_segments,generation_lock);
   check(failed==RegionHandoffJournalGenerationRecoveryResult::NoRecoverableGeneration&&
         sentinel.transfer_count()==1&&sentinel.latest(9900,{7},{10},{20},12).has_value()&&
         !sentinel.recovery_required(),
         "leave live journal unchanged when all manifest generations fail");
  }
 }

 // A present but corrupt active checkpoint must fall back to the previous
 // complete generation, just like a missing active log segment.
 const auto corrupt_generation_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-corrupt-generation-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCheckpointStore cps(corrupt_generation_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore logs(corrupt_generation_root/"segments");
  FileRegionHandoffJournalManifestStore mfs(corrupt_generation_root/"manifests");
  FileRegionHandoffJournalCoordinationLock corrupt_generation_lock(corrupt_generation_root/"journal.lock");
  check(corrupt_generation_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire journal lock before corrupt-generation manifest publication");
  auto cp1=checkpoint;cp1.generation=51;
  auto log1=segment;log1.generation=61;log1.base_sequence=cp1.last_global_sequence;
  log1.records.front().sequence=log1.base_sequence+1;
  auto cp1_bytes=RegionHandoffJournalCheckpointCodec::encode(cp1);
  auto log1_bytes=RegionHandoffJournalLogSegmentCodec::encode(log1);
  auto cp2=cp1;cp2.generation=52;
  auto log2=log1;log2.generation=62;
  auto cp2_bytes=RegionHandoffJournalCheckpointCodec::encode(cp2);
  auto log2_bytes=RegionHandoffJournalLogSegmentCodec::encode(log2);
  check(cp1_bytes&&log1_bytes&&cp2_bytes&&log2_bytes,
        "encode two generations for corrupt-checkpoint fallback");
  if(cp1_bytes&&log1_bytes&&cp2_bytes&&log2_bytes){
   check(cps.publish(cp1,corrupt_generation_lock)==RegionHandoffJournalCheckpointStoreResult::Durable&&
         logs.publish(log1,corrupt_generation_lock)==RegionHandoffJournalLogSegmentStoreResult::Durable,
         "publish previous complete recovery generation");
   RegionHandoffJournalManifest previous_manifest{1,51,61,cp1.last_global_sequence,
    region_handoff_journal_detail::checksum(*cp1_bytes),
    RegionHandoffJournalLogSegmentCodec::digest(*log1_bytes)};
   check(mfs.publish(previous_manifest,corrupt_generation_lock)==RegionHandoffJournalManifestStoreResult::Durable,
         "publish previous manifest before corrupt active generation");
   check(cps.publish(cp2,corrupt_generation_lock)==RegionHandoffJournalCheckpointStoreResult::Durable&&
         logs.publish(log2,corrupt_generation_lock)==RegionHandoffJournalLogSegmentStoreResult::Durable,
         "publish active recovery generation files");
   RegionHandoffJournalManifest active_manifest{2,52,62,cp2.last_global_sequence,
    region_handoff_journal_detail::checksum(*cp2_bytes),
    RegionHandoffJournalLogSegmentCodec::digest(*log2_bytes)};
   check(mfs.publish(active_manifest,corrupt_generation_lock)==RegionHandoffJournalManifestStoreResult::Durable,
         "publish active manifest with initially valid checkpoint");
   // A corrupt previous manifest must not prevent recovery from a valid active generation.
   const auto previous_manifest_path=corrupt_generation_root/"manifests"/"manifest.previous.dwhm";
   const auto previous_manifest_bytes=RegionHandoffJournalManifestCodec::encode(previous_manifest);
   check(previous_manifest_bytes.has_value(),"encode previous manifest for corruption fallback regression");
   {
    std::ofstream corrupt_previous(previous_manifest_path,std::ios::binary|std::ios::trunc);
    const char damage[]={'D','W','H','M'};
    corrupt_previous.write(damage,sizeof(damage));
   }
   RegionHandoffJournal recovered_with_corrupt_previous;
   const auto active_with_corrupt_previous=FileRegionHandoffJournalGenerationRecovery::recover(
    recovered_with_corrupt_previous,mfs,cps,logs,corrupt_generation_lock);
   check(active_with_corrupt_previous==RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
         recovered_with_corrupt_previous.next_sequence()==cp2.last_global_sequence+2&&
         recovered_with_corrupt_previous.latest(9002,{7},{10},{20},12).has_value(),
         "recover valid active generation when previous manifest is corrupt");
   if(previous_manifest_bytes){
    std::ofstream restore_previous(previous_manifest_path,std::ios::binary|std::ios::trunc);
    restore_previous.write(reinterpret_cast<const char*>(previous_manifest_bytes->data()),
                           static_cast<std::streamsize>(previous_manifest_bytes->size()));
   }
   const auto active_checkpoint_path=corrupt_generation_root/"checkpoints"/"checkpoint-52.dwhc";
   // An existing but unreadable active file is not proof of corruption. Do not
   // roll back to the previous generation when the read outcome is ambiguous.
   std::error_code checkpoint_io_error;
   std::filesystem::remove(active_checkpoint_path,checkpoint_io_error);
   checkpoint_io_error.clear();
   std::filesystem::create_directory(active_checkpoint_path,checkpoint_io_error);
   check(!checkpoint_io_error,"replace active checkpoint with unreadable directory fixture");
   if(!checkpoint_io_error){
    RegionHandoffJournal io_sentinel;
    MemoryStore io_sentinel_store;
    auto io_record=r;io_record.transfer_id=9911;
    check(io_sentinel.append(io_sentinel_store,io_record),"seed journal before ambiguous checkpoint read");
    const auto io_result=FileRegionHandoffJournalGenerationRecovery::recover(
     io_sentinel,mfs,cps,logs,corrupt_generation_lock);
    check(io_result==RegionHandoffJournalGenerationRecoveryResult::Indeterminate&&
          io_sentinel.transfer_count()==1&&io_sentinel.latest(9911,{7},{10},{20},12).has_value(),
          "do not fall back when active checkpoint read fails with I/O error");
    std::filesystem::remove_all(active_checkpoint_path,checkpoint_io_error);
    checkpoint_io_error.clear();
    std::ofstream restore(active_checkpoint_path,std::ios::binary|std::ios::trunc);
    restore.write(reinterpret_cast<const char*>(cp2_bytes->data()),
                  static_cast<std::streamsize>(cp2_bytes->size()));
   }
   {
    std::ofstream corrupt(active_checkpoint_path,std::ios::binary|std::ios::trunc);
    const char damage[]={'D','W','H','C'};
    corrupt.write(damage,sizeof(damage));
   }
   RegionHandoffJournal recovered;
   check(corrupt_generation_lock.owns_lock(),
         "retain journal-wide lock through corrupt-generation fallback recovery");
   const auto fallback=FileRegionHandoffJournalGenerationRecovery::recover(
    recovered,mfs,cps,logs,corrupt_generation_lock);
   check(fallback==RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious&&
         recovered.next_sequence()==cp1.last_global_sequence+2&&
         recovered.latest(9002,{7},{10},{20},12).has_value(),
         "fall back when active checkpoint file is present but corrupt");
   // Restore the active checkpoint, then corrupt only its referenced log segment.
   {
    std::ofstream restore(active_checkpoint_path,std::ios::binary|std::ios::trunc);
    restore.write(reinterpret_cast<const char*>(cp2_bytes->data()),
                  static_cast<std::streamsize>(cp2_bytes->size()));
    check(static_cast<bool>(restore),"restore active checkpoint after corruption fallback test");
   }
   // A missing active checkpoint is also an unusable candidate, not an
   // ambiguous read. The previous complete generation remains recoverable.
   std::error_code missing_checkpoint_error;
   std::filesystem::remove(active_checkpoint_path,missing_checkpoint_error);
   check(!missing_checkpoint_error,"remove active checkpoint before missing-artifact fallback test");
   RegionHandoffJournal recovered_missing_checkpoint;
   const auto missing_checkpoint_fallback=FileRegionHandoffJournalGenerationRecovery::recover(
    recovered_missing_checkpoint,mfs,cps,logs,corrupt_generation_lock);
   check(missing_checkpoint_fallback==RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious&&
         recovered_missing_checkpoint.next_sequence()==cp1.last_global_sequence+2&&
         recovered_missing_checkpoint.latest(9002,{7},{10},{20},12).has_value(),
         "fall back to previous generation when active checkpoint is missing");
   {
    std::ofstream restore(active_checkpoint_path,std::ios::binary|std::ios::trunc);
    restore.write(reinterpret_cast<const char*>(cp2_bytes->data()),
                  static_cast<std::streamsize>(cp2_bytes->size()));
    check(static_cast<bool>(restore),"restore active checkpoint after missing-artifact fallback test");
   }
   const auto active_segment_path=corrupt_generation_root/"segments"/"log-segment-62.dwhl";
   // Apply the same fail-closed rule to a present but unreadable log segment.
   std::error_code segment_io_error;
   std::filesystem::remove(active_segment_path,segment_io_error);
   segment_io_error.clear();
   std::filesystem::create_directory(active_segment_path,segment_io_error);
   check(!segment_io_error,"replace active log segment with unreadable directory fixture");
   if(!segment_io_error){
    RegionHandoffJournal io_segment_sentinel;
    MemoryStore io_segment_store;
    auto io_segment_record=r;io_segment_record.transfer_id=9912;
    check(io_segment_sentinel.append(io_segment_store,io_segment_record),
          "seed journal before ambiguous log segment read");
    const auto io_segment_result=FileRegionHandoffJournalGenerationRecovery::recover(
     io_segment_sentinel,mfs,cps,logs,corrupt_generation_lock);
    check(io_segment_result==RegionHandoffJournalGenerationRecoveryResult::Indeterminate&&
          io_segment_sentinel.transfer_count()==1&&
          io_segment_sentinel.latest(9912,{7},{10},{20},12).has_value(),
          "do not fall back when active log segment read fails with I/O error");
    std::filesystem::remove_all(active_segment_path,segment_io_error);
    segment_io_error.clear();
    std::ofstream restore(active_segment_path,std::ios::binary|std::ios::trunc);
    restore.write(reinterpret_cast<const char*>(log2_bytes->data()),
                  static_cast<std::streamsize>(log2_bytes->size()));
   }
   {
    std::ofstream corrupt(active_segment_path,std::ios::binary|std::ios::trunc);
    const char damage[]={'D','W','H','L'};
    corrupt.write(damage,sizeof(damage));
   }
   RegionHandoffJournal recovered_corrupt_segment;
   const auto segment_fallback=FileRegionHandoffJournalGenerationRecovery::recover(
    recovered_corrupt_segment,mfs,cps,logs,corrupt_generation_lock);
   check(segment_fallback==RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious&&
         recovered_corrupt_segment.next_sequence()==cp1.last_global_sequence+2&&
         recovered_corrupt_segment.latest(9002,{7},{10},{20},12).has_value(),
         "fall back when active log segment is present but corrupt");
   // A validly encoded replacement must still be rejected when its digest
   // no longer matches the active manifest.
   auto tampered_log2=log2;
   tampered_log2.records.front().transfer_id+=1;
   auto tampered_log2_bytes=RegionHandoffJournalLogSegmentCodec::encode(tampered_log2);
   check(tampered_log2_bytes.has_value(),
         "encode a valid replacement segment with changed record content");
   if(tampered_log2_bytes){
    {
     std::ofstream replace(active_segment_path,std::ios::binary|std::ios::trunc);
     replace.write(reinterpret_cast<const char*>(tampered_log2_bytes->data()),
                   static_cast<std::streamsize>(tampered_log2_bytes->size()));
    }
    RegionHandoffJournal recovered_digest_mismatch;
    const auto digest_fallback=FileRegionHandoffJournalGenerationRecovery::recover(
     recovered_digest_mismatch,mfs,cps,logs,corrupt_generation_lock);
    check(digest_fallback==RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious&&
          recovered_digest_mismatch.next_sequence()==cp1.last_global_sequence+2&&
          recovered_digest_mismatch.latest(9002,{7},{10},{20},12).has_value(),
          "reject validly encoded active log segment when manifest digest mismatches");
   }
   // A verifiably corrupt active manifest is skippable; unlike an I/O error,
   // it must allow recovery to use the previous complete generation.
   const auto active_manifest_path=corrupt_generation_root/"manifests"/"manifest.active.dwhm";
   {
    std::ofstream corrupt_manifest(active_manifest_path,std::ios::binary|std::ios::trunc);
    const char damage[]={'D','W','H','M'};
    corrupt_manifest.write(damage,sizeof(damage));
   }
   RegionHandoffJournal recovered_corrupt_manifest;
   const auto manifest_fallback=FileRegionHandoffJournalGenerationRecovery::recover(
    recovered_corrupt_manifest,mfs,cps,logs,corrupt_generation_lock);
   check(manifest_fallback==RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious&&
         recovered_corrupt_manifest.next_sequence()==cp1.last_global_sequence+2&&
         recovered_corrupt_manifest.latest(9002,{7},{10},{20},12).has_value(),
         "fall back when active manifest is present but corrupt");
   // If the active manifest itself is missing, the sole surviving candidate is still previous.
   std::error_code remove_active_manifest_error;
   std::filesystem::remove(corrupt_generation_root/"manifests"/"manifest.active.dwhm",
                           remove_active_manifest_error);
   check(!remove_active_manifest_error,"remove active manifest before previous-only recovery");
   RegionHandoffJournal previous_only_recovery;
   const auto previous_only_result=FileRegionHandoffJournalGenerationRecovery::recover(
    previous_only_recovery,mfs,cps,logs,corrupt_generation_lock);
   check(previous_only_result==RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious&&
         previous_only_recovery.next_sequence()==cp1.last_global_sequence+2&&
         previous_only_recovery.latest(9002,{7},{10},{20},12).has_value(),
         "classify recovery from the only surviving previous manifest correctly");
   // If both manifest files exist but are corrupt, recovery reports InvalidManifest
   // and must leave the caller's live journal untouched.
   {
    std::ofstream corrupt_active(active_manifest_path,std::ios::binary|std::ios::trunc);
    const char damage[]={'D','W','H','M'};
    corrupt_active.write(damage,sizeof(damage));
   }
   {
    std::ofstream corrupt_previous(previous_manifest_path,std::ios::binary|std::ios::trunc);
    const char damage[]={'D','W','H','M'};
    corrupt_previous.write(damage,sizeof(damage));
   }
   RegionHandoffJournal no_manifest_sentinel;
   MemoryStore no_manifest_store;
   auto no_manifest_record=r;no_manifest_record.transfer_id=9913;
   check(no_manifest_sentinel.append(no_manifest_store,no_manifest_record),
         "seed live journal before all-manifests-corrupt recovery");
   const auto no_manifest_result=FileRegionHandoffJournalGenerationRecovery::recover(
    no_manifest_sentinel,mfs,cps,logs,corrupt_generation_lock);
   check(no_manifest_result==RegionHandoffJournalGenerationRecoveryResult::InvalidManifest&&
         no_manifest_sentinel.transfer_count()==1&&
         no_manifest_sentinel.latest(9913,{7},{10},{20},12).has_value(),
         "reject recovery when both manifests are corrupt without mutating live journal");
   // Valid manifests with unusable referenced generations are different from
   // having no manifest candidates at all: recovery must report
   // NoRecoverableGeneration and preserve the caller's live journal.
   const auto active_manifest_bytes=RegionHandoffJournalManifestCodec::encode(active_manifest);
   check(active_manifest_bytes.has_value(),"encode active manifest for no-recoverable-generation regression");
   if(previous_manifest_bytes&&active_manifest_bytes){
    {
     std::ofstream restore_active(active_manifest_path,std::ios::binary|std::ios::trunc);
     restore_active.write(reinterpret_cast<const char*>(active_manifest_bytes->data()),
                          static_cast<std::streamsize>(active_manifest_bytes->size()));
    }
    {
     std::ofstream restore_previous(previous_manifest_path,std::ios::binary|std::ios::trunc);
     restore_previous.write(reinterpret_cast<const char*>(previous_manifest_bytes->data()),
                             static_cast<std::streamsize>(previous_manifest_bytes->size()));
    }
    const auto previous_checkpoint_path=corrupt_generation_root/"checkpoints"/"checkpoint-51.dwhc";
    {
     std::ofstream corrupt_active_checkpoint(active_checkpoint_path,std::ios::binary|std::ios::trunc);
     const char damage[]={'D','W','H','C'};
     corrupt_active_checkpoint.write(damage,sizeof(damage));
    }
    {
     std::ofstream corrupt_previous_checkpoint(previous_checkpoint_path,std::ios::binary|std::ios::trunc);
     const char damage[]={'D','W','H','C'};
     corrupt_previous_checkpoint.write(damage,sizeof(damage));
    }
    RegionHandoffJournal no_generation_sentinel;
    MemoryStore no_generation_store;
    auto no_generation_record=r;no_generation_record.transfer_id=9914;
    check(no_generation_sentinel.append(no_generation_store,no_generation_record),
          "seed live journal before no-recoverable-generation recovery");
    const auto no_generation_result=FileRegionHandoffJournalGenerationRecovery::recover(
     no_generation_sentinel,mfs,cps,logs,corrupt_generation_lock);
    check(no_generation_result==RegionHandoffJournalGenerationRecoveryResult::NoRecoverableGeneration&&
          no_generation_sentinel.transfer_count()==1&&
          no_generation_sentinel.latest(9914,{7},{10},{20},12).has_value(),
          "preserve live journal when valid manifests reference only corrupt generations");
    // Keep both checkpoints valid and make both referenced log segments
    // structurally corrupt. Recovery must reject every manifest candidate
    // without replacing the caller's existing journal.
    {
     std::ofstream restore_active_checkpoint(active_checkpoint_path,std::ios::binary|std::ios::trunc);
     restore_active_checkpoint.write(reinterpret_cast<const char*>(cp2_bytes->data()),
                                     static_cast<std::streamsize>(cp2_bytes->size()));
    }
    {
     std::ofstream restore_previous_checkpoint(previous_checkpoint_path,std::ios::binary|std::ios::trunc);
     restore_previous_checkpoint.write(reinterpret_cast<const char*>(cp1_bytes->data()),
                                       static_cast<std::streamsize>(cp1_bytes->size()));
    }
    const auto previous_segment_path=corrupt_generation_root/"segments"/"log-segment-61.dwhl";
    {
     std::ofstream corrupt_active_segment(active_segment_path,std::ios::binary|std::ios::trunc);
     const char damage[]={'D','W','H','L'};
     corrupt_active_segment.write(damage,sizeof(damage));
    }
    {
     std::ofstream corrupt_previous_segment(previous_segment_path,std::ios::binary|std::ios::trunc);
     const char damage[]={'D','W','H','L'};
     corrupt_previous_segment.write(damage,sizeof(damage));
    }
    RegionHandoffJournal no_segment_generation_sentinel;
    MemoryStore no_segment_generation_store;
    auto no_segment_generation_record=r;no_segment_generation_record.transfer_id=9915;
    check(no_segment_generation_sentinel.append(no_segment_generation_store,no_segment_generation_record),
          "seed live journal before no-recoverable-segment-generation recovery");
    const auto no_segment_generation_result=FileRegionHandoffJournalGenerationRecovery::recover(
     no_segment_generation_sentinel,mfs,cps,logs,corrupt_generation_lock);
    check(no_segment_generation_result==RegionHandoffJournalGenerationRecoveryResult::NoRecoverableGeneration&&
          no_segment_generation_sentinel.transfer_count()==1&&
          no_segment_generation_sentinel.latest(9915,{7},{10},{20},12).has_value(),
          "preserve live journal when valid manifests reference only corrupt log segments");

    // A non-regular active checkpoint is an ambiguous read, not verifiable
    // corruption. Do not fall back to the previous generation on I/O ambiguity.
    std::error_code remove_active_checkpoint_error;
    std::filesystem::remove(active_checkpoint_path,remove_active_checkpoint_error);
    check(!remove_active_checkpoint_error,"remove active checkpoint before ambiguous-read fixture");
    std::error_code create_active_checkpoint_directory_error;
    std::filesystem::create_directory(active_checkpoint_path,create_active_checkpoint_directory_error);
    check(!create_active_checkpoint_directory_error,"create active checkpoint directory for ambiguous-read fixture");
    if(!create_active_checkpoint_directory_error){
     RegionHandoffJournal ambiguous_checkpoint_sentinel;
     MemoryStore ambiguous_checkpoint_store;
     auto ambiguous_checkpoint_record=r;ambiguous_checkpoint_record.transfer_id=9919;
     check(ambiguous_checkpoint_sentinel.append(ambiguous_checkpoint_store,ambiguous_checkpoint_record),
           "seed live journal before ambiguous checkpoint read recovery");
     const auto ambiguous_checkpoint_result=FileRegionHandoffJournalGenerationRecovery::recover(
      ambiguous_checkpoint_sentinel,mfs,cps,logs,corrupt_generation_lock);
     check(ambiguous_checkpoint_result==RegionHandoffJournalGenerationRecoveryResult::Indeterminate&&
           ambiguous_checkpoint_sentinel.transfer_count()==1&&
           ambiguous_checkpoint_sentinel.latest(9919,{7},{10},{20},12).has_value(),
           "do not fall back when active checkpoint read is ambiguous");
     std::error_code remove_active_checkpoint_directory_error;
     std::filesystem::remove_all(active_checkpoint_path,remove_active_checkpoint_directory_error);
     check(!remove_active_checkpoint_directory_error,"remove ambiguous active checkpoint directory fixture");
    }
    {
     std::ofstream restore_active_checkpoint(active_checkpoint_path,std::ios::binary|std::ios::trunc);
     restore_active_checkpoint.write(reinterpret_cast<const char*>(cp2_bytes->data()),
                                     static_cast<std::streamsize>(cp2_bytes->size()));
     check(static_cast<bool>(restore_active_checkpoint),"restore active checkpoint after ambiguous-read fixture");
    }

    // An ambiguous read of the previous checkpoint must not be
    // downgraded to NoRecoverableGeneration when active data is corrupt.
    std::error_code remove_previous_checkpoint_error;
    std::filesystem::remove(previous_checkpoint_path,remove_previous_checkpoint_error);
    check(!remove_previous_checkpoint_error,"remove previous checkpoint before ambiguous-read fixture");
    std::error_code create_previous_checkpoint_directory_error;
    std::filesystem::create_directory(previous_checkpoint_path,create_previous_checkpoint_directory_error);
    check(!create_previous_checkpoint_directory_error,"create previous checkpoint directory for ambiguous-read fixture");
    if(!create_previous_checkpoint_directory_error){
     {
      std::ofstream corrupt_active_checkpoint(active_checkpoint_path,std::ios::binary|std::ios::trunc);
      const char damage[]={'D','W','H','C'};
      corrupt_active_checkpoint.write(damage,sizeof(damage));
     }
     RegionHandoffJournal ambiguous_previous_checkpoint_sentinel;
     MemoryStore ambiguous_previous_checkpoint_store;
     auto ambiguous_previous_checkpoint_record=r;ambiguous_previous_checkpoint_record.transfer_id=9920;
     check(ambiguous_previous_checkpoint_sentinel.append(ambiguous_previous_checkpoint_store,
                                                         ambiguous_previous_checkpoint_record),
           "seed live journal before ambiguous previous checkpoint recovery");
     const auto ambiguous_previous_checkpoint_result=FileRegionHandoffJournalGenerationRecovery::recover(
      ambiguous_previous_checkpoint_sentinel,mfs,cps,logs,corrupt_generation_lock);
     check(ambiguous_previous_checkpoint_result==RegionHandoffJournalGenerationRecoveryResult::Indeterminate&&
           ambiguous_previous_checkpoint_sentinel.transfer_count()==1&&
           ambiguous_previous_checkpoint_sentinel.latest(9920,{7},{10},{20},12).has_value(),
           "report indeterminate when previous checkpoint read is ambiguous");
     std::error_code remove_previous_checkpoint_directory_error;
     std::filesystem::remove_all(previous_checkpoint_path,remove_previous_checkpoint_directory_error);
     check(!remove_previous_checkpoint_directory_error,"remove ambiguous previous checkpoint directory fixture");
    }
    {
     std::ofstream restore_active_checkpoint(active_checkpoint_path,std::ios::binary|std::ios::trunc);
     restore_active_checkpoint.write(reinterpret_cast<const char*>(cp2_bytes->data()),
                                     static_cast<std::streamsize>(cp2_bytes->size()));
     check(static_cast<bool>(restore_active_checkpoint),"restore active checkpoint after previous ambiguous-read fixture");
    }
    {
     std::ofstream restore_previous_checkpoint(previous_checkpoint_path,std::ios::binary|std::ios::trunc);
     restore_previous_checkpoint.write(reinterpret_cast<const char*>(cp1_bytes->data()),
                                       static_cast<std::streamsize>(cp1_bytes->size()));
     check(static_cast<bool>(restore_previous_checkpoint),"restore previous checkpoint after ambiguous-read fixture");
    }

    // A non-regular active segment is an ambiguous read, not verifiable
    // corruption. Recovery must fail closed instead of falling back.
    std::error_code remove_active_segment_error;
    std::filesystem::remove(active_segment_path,remove_active_segment_error);
    check(!remove_active_segment_error,"remove corrupt active segment before ambiguous-read fixture");
    std::error_code create_active_segment_directory_error;
    std::filesystem::create_directory(active_segment_path,create_active_segment_directory_error);
    check(!create_active_segment_directory_error,"create active segment directory for ambiguous-read fixture");
    if(!create_active_segment_directory_error){
     RegionHandoffJournal ambiguous_segment_sentinel;
     MemoryStore ambiguous_segment_store;
     auto ambiguous_segment_record=r;ambiguous_segment_record.transfer_id=9917;
     check(ambiguous_segment_sentinel.append(ambiguous_segment_store,ambiguous_segment_record),
           "seed live journal before ambiguous segment read recovery");
     const auto ambiguous_segment_result=FileRegionHandoffJournalGenerationRecovery::recover(
      ambiguous_segment_sentinel,mfs,cps,logs,corrupt_generation_lock);
     check(ambiguous_segment_result==RegionHandoffJournalGenerationRecoveryResult::Indeterminate&&
           ambiguous_segment_sentinel.transfer_count()==1&&
           ambiguous_segment_sentinel.latest(9917,{7},{10},{20},12).has_value(),
           "do not fall back when active segment read is ambiguous");
     std::error_code remove_active_segment_directory_error;
     std::filesystem::remove_all(active_segment_path,remove_active_segment_directory_error);
     check(!remove_active_segment_directory_error,"remove ambiguous active segment directory fixture");
    }
    {
     std::ofstream restore_active_segment(active_segment_path,std::ios::binary|std::ios::trunc);
     restore_active_segment.write(reinterpret_cast<const char*>(log2_bytes->data()),
                                  static_cast<std::streamsize>(log2_bytes->size()));
    }

        // The active segment is verifiably corrupt, but an ambiguous read of the
    // previous segment must stop recovery rather than being reported as
    // NoRecoverableGeneration. Preserve the caller's live journal.
    const auto checkpoint_fallback_previous_segment_path=
     corrupt_generation_root/"segments"/"log-segment-61.dwhl";
    {
     std::ofstream corrupt_active_segment(active_segment_path,std::ios::binary|std::ios::trunc);
     const char damage[]={'D','W','H','L'};
     corrupt_active_segment.write(damage,sizeof(damage));
     check(static_cast<bool>(corrupt_active_segment),"corrupt active segment before ambiguous previous-segment read");
    }
    std::error_code remove_previous_segment_error;
    std::filesystem::remove(checkpoint_fallback_previous_segment_path,remove_previous_segment_error);
    check(!remove_previous_segment_error,"remove previous segment before ambiguous-read fixture");
    std::error_code create_previous_segment_directory_error;
    std::filesystem::create_directory(checkpoint_fallback_previous_segment_path,
                                      create_previous_segment_directory_error);
    check(!create_previous_segment_directory_error,"create previous segment directory for ambiguous-read fixture");
    if(!create_previous_segment_directory_error){
     RegionHandoffJournal ambiguous_previous_segment_sentinel;
     MemoryStore ambiguous_previous_segment_store;
     auto ambiguous_previous_segment_record=r;ambiguous_previous_segment_record.transfer_id=9921;
     check(ambiguous_previous_segment_sentinel.append(ambiguous_previous_segment_store,
                                                       ambiguous_previous_segment_record),
           "seed live journal before ambiguous previous-segment recovery");
     const auto ambiguous_previous_segment_result=FileRegionHandoffJournalGenerationRecovery::recover(
      ambiguous_previous_segment_sentinel,mfs,cps,logs,corrupt_generation_lock);
     check(ambiguous_previous_segment_result==RegionHandoffJournalGenerationRecoveryResult::Indeterminate&&
           ambiguous_previous_segment_sentinel.transfer_count()==1&&
           ambiguous_previous_segment_sentinel.latest(9921,{7},{10},{20},12).has_value(),
           "report indeterminate when previous segment read is ambiguous");
     std::error_code remove_previous_segment_directory_error;
     std::filesystem::remove_all(checkpoint_fallback_previous_segment_path,
                                 remove_previous_segment_directory_error);
     check(!remove_previous_segment_directory_error,"remove ambiguous previous segment directory fixture");
    }
    {
     std::ofstream restore_active_segment(active_segment_path,std::ios::binary|std::ios::trunc);
     restore_active_segment.write(reinterpret_cast<const char*>(log2_bytes->data()),
                                  static_cast<std::streamsize>(log2_bytes->size()));
     check(static_cast<bool>(restore_active_segment),"restore active segment after previous ambiguous-read fixture");
    }
    {
     std::ofstream restore_previous_segment(checkpoint_fallback_previous_segment_path,
                                            std::ios::binary|std::ios::trunc);
     restore_previous_segment.write(reinterpret_cast<const char*>(log1_bytes->data()),
                                     static_cast<std::streamsize>(log1_bytes->size()));
     check(static_cast<bool>(restore_previous_segment),
           "restore previous log segment before checkpoint digest fallback");
    }

    // A checkpoint can be structurally valid yet fail the digest committed
    // by its manifest. Recovery must reject it and use the previous generation.
    auto tampered_checkpoint=cp2;
    check(!tampered_checkpoint.latest_records.empty(),
          "active checkpoint has records for valid-content digest mismatch test");
    if(!tampered_checkpoint.latest_records.empty()){
     tampered_checkpoint.latest_records.front().transfer_id+=100000;
     const auto tampered_checkpoint_bytes=RegionHandoffJournalCheckpointCodec::encode(tampered_checkpoint);
     check(tampered_checkpoint_bytes.has_value(),
           "encode structurally valid active checkpoint with changed record content");
     if(tampered_checkpoint_bytes){
      {
       std::ofstream replace(active_checkpoint_path,std::ios::binary|std::ios::trunc);
       replace.write(reinterpret_cast<const char*>(tampered_checkpoint_bytes->data()),
                     static_cast<std::streamsize>(tampered_checkpoint_bytes->size()));
      }
      RegionHandoffJournal recovered_checkpoint_digest_mismatch;
      const auto checkpoint_digest_fallback=FileRegionHandoffJournalGenerationRecovery::recover(
       recovered_checkpoint_digest_mismatch,mfs,cps,logs,corrupt_generation_lock);
      check(checkpoint_digest_fallback==RegionHandoffJournalGenerationRecoveryResult::RecoveredPrevious&&
            recovered_checkpoint_digest_mismatch.next_sequence()==cp1.last_global_sequence+2&&
            recovered_checkpoint_digest_mismatch.latest(9002,{7},{10},{20},12).has_value(),
            "reject validly encoded active checkpoint when manifest digest mismatches");
     }
     {
      std::ofstream restore(active_checkpoint_path,std::ios::binary|std::ios::trunc);
      restore.write(reinterpret_cast<const char*>(cp2_bytes->data()),
                    static_cast<std::streamsize>(cp2_bytes->size()));
     }
    }

    // A previous checkpoint with valid encoding but a mismatched manifest
    // digest is not a recoverable fallback when the active checkpoint is corrupt.
    auto tampered_previous_checkpoint=cp1;
    check(!tampered_previous_checkpoint.latest_records.empty(),
          "previous checkpoint has records for valid-content digest mismatch test");
    if(!tampered_previous_checkpoint.latest_records.empty()){
     tampered_previous_checkpoint.latest_records.front().transfer_id+=100000;
     const auto tampered_previous_checkpoint_bytes=
      RegionHandoffJournalCheckpointCodec::encode(tampered_previous_checkpoint);
     check(tampered_previous_checkpoint_bytes.has_value(),
           "encode structurally valid previous checkpoint with changed record content");
     if(tampered_previous_checkpoint_bytes){
      {
       std::ofstream corrupt_active_checkpoint(active_checkpoint_path,std::ios::binary|std::ios::trunc);
       const char damage[]={'D','W','H','C'};
       corrupt_active_checkpoint.write(damage,sizeof(damage));
      }
      {
       std::ofstream replace_previous_checkpoint(previous_checkpoint_path,
                                                  std::ios::binary|std::ios::trunc);
       replace_previous_checkpoint.write(
        reinterpret_cast<const char*>(tampered_previous_checkpoint_bytes->data()),
        static_cast<std::streamsize>(tampered_previous_checkpoint_bytes->size()));
      }
      RegionHandoffJournal previous_checkpoint_digest_sentinel;
      MemoryStore previous_checkpoint_digest_store;
      auto previous_checkpoint_digest_record=r;
      previous_checkpoint_digest_record.transfer_id=9918;
      check(previous_checkpoint_digest_sentinel.append(previous_checkpoint_digest_store,
                                                       previous_checkpoint_digest_record),
            "seed live journal before previous checkpoint digest mismatch recovery");
      const auto previous_checkpoint_digest_result=FileRegionHandoffJournalGenerationRecovery::recover(
       previous_checkpoint_digest_sentinel,mfs,cps,logs,corrupt_generation_lock);
      check(previous_checkpoint_digest_result==
              RegionHandoffJournalGenerationRecoveryResult::NoRecoverableGeneration&&
            previous_checkpoint_digest_sentinel.transfer_count()==1&&
            previous_checkpoint_digest_sentinel.latest(9918,{7},{10},{20},12).has_value(),
            "reject previous checkpoint when its manifest digest mismatches without mutating live journal");
     }
     {
      std::ofstream restore_active_checkpoint(active_checkpoint_path,std::ios::binary|std::ios::trunc);
      restore_active_checkpoint.write(reinterpret_cast<const char*>(cp2_bytes->data()),
                                      static_cast<std::streamsize>(cp2_bytes->size()));
     }
     {
      std::ofstream restore_previous_checkpoint(previous_checkpoint_path,std::ios::binary|std::ios::trunc);
      restore_previous_checkpoint.write(reinterpret_cast<const char*>(cp1_bytes->data()),
                                        static_cast<std::streamsize>(cp1_bytes->size()));
     }
    }

    // Both manifests can be structurally valid while disagreeing with the
    // checkpoint's committed sequence. Such candidates must not be replayed.
    {
     const auto mismatch_previous_segment_path=corrupt_generation_root/"segments"/"log-segment-61.dwhl";
     auto mismatched_active=active_manifest;
     mismatched_active.base_sequence=cp2.last_global_sequence+1;
     auto mismatched_previous=previous_manifest;
     mismatched_previous.base_sequence=cp1.last_global_sequence+1;
     const auto mismatched_active_bytes=RegionHandoffJournalManifestCodec::encode(mismatched_active);
     const auto mismatched_previous_bytes=RegionHandoffJournalManifestCodec::encode(mismatched_previous);
     check(mismatched_active_bytes&&mismatched_previous_bytes,
           "encode structurally valid manifests with checkpoint sequence mismatches");
     if(mismatched_active_bytes&&mismatched_previous_bytes){
      {
       std::ofstream write_active(active_manifest_path,std::ios::binary|std::ios::trunc);
       write_active.write(reinterpret_cast<const char*>(mismatched_active_bytes->data()),
                          static_cast<std::streamsize>(mismatched_active_bytes->size()));
      }
      {
       std::ofstream write_previous(previous_manifest_path,std::ios::binary|std::ios::trunc);
       write_previous.write(reinterpret_cast<const char*>(mismatched_previous_bytes->data()),
                            static_cast<std::streamsize>(mismatched_previous_bytes->size()));
      }
      {
       std::ofstream restore_active_segment(active_segment_path,std::ios::binary|std::ios::trunc);
       restore_active_segment.write(reinterpret_cast<const char*>(log2_bytes->data()),
                                    static_cast<std::streamsize>(log2_bytes->size()));
      }
      {
       std::ofstream restore_previous_segment(mismatch_previous_segment_path,std::ios::binary|std::ios::trunc);
       restore_previous_segment.write(reinterpret_cast<const char*>(log1_bytes->data()),
                                      static_cast<std::streamsize>(log1_bytes->size()));
      }
      RegionHandoffJournal sequence_mismatch_sentinel;
      MemoryStore sequence_mismatch_store;
      auto sequence_mismatch_record=r;sequence_mismatch_record.transfer_id=9916;
      check(sequence_mismatch_sentinel.append(sequence_mismatch_store,sequence_mismatch_record),
            "seed live journal before manifest/checkpoint sequence mismatch recovery");
      const auto sequence_mismatch_result=FileRegionHandoffJournalGenerationRecovery::recover(
       sequence_mismatch_sentinel,mfs,cps,logs,corrupt_generation_lock);
      check(sequence_mismatch_result==RegionHandoffJournalGenerationRecoveryResult::NoRecoverableGeneration&&
            sequence_mismatch_sentinel.transfer_count()==1&&
            sequence_mismatch_sentinel.latest(9916,{7},{10},{20},12).has_value(),
            "reject all manifest candidates whose base sequence disagrees with valid checkpoints");
     }
    }
   }
  }
 }
 std::error_code corrupt_generation_cleanup_error;
 std::filesystem::remove_all(corrupt_generation_root,corrupt_generation_cleanup_error);
 check(!corrupt_generation_cleanup_error,"remove corrupt generation recovery test directory");

 std::error_code generation_cleanup_error;
 std::filesystem::remove_all(generation_root,generation_cleanup_error);
 check(!generation_cleanup_error,"remove generation recovery test directory");


 // An append racing the manifest commit must wait for rotation and land only
 // in the newly committed mutable segment.
 const auto rotation_append_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-rotation-append-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCoordinationLock append_lock(rotation_append_root/"journal.lock");
  check(append_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for append-versus-rotation serialization");
  FileRegionHandoffJournalCheckpointStore append_checkpoints(rotation_append_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore append_sealed(rotation_append_root/"sealed");
  FileRegionHandoffJournalManifestStore append_manifests(rotation_append_root/"manifests");
  FileRegionHandoffJournalActiveSegmentStore append_old(rotation_append_root/"active-100.dwhl");
  FileRegionHandoffJournalActiveSegmentStore append_new(rotation_append_root/"active-101.dwhl");
  check(append_old.initialize(100,0,append_lock)==
        FileRegionHandoffJournalActiveSegmentResult::Durable,
        "initialize old segment for append-versus-rotation test");
  FileRegionHandoffJournalActiveSegmentAdapter append_writer(append_old,100,0,append_lock);
  RegionHandoffJournal append_journal;
  check(append_journal.recover(append_writer),"recover old segment before racing append");
  RegionHandoffJournalRecord first;
  first.transfer_id=10001;first.region={7};first.source={10};
  first.target={20};first.source_epoch=12;
  check(append_journal.append(append_writer,first,&append_lock),
        "append initial record before racing rotation");

  std::atomic<bool> manifest_entered{false},allow_manifest_commit{false};
  BlockingManifestPublisher blocking_manifests{append_manifests,manifest_entered,allow_manifest_commit};
  FileRegionHandoffJournalRotationResult rotate_result=
      FileRegionHandoffJournalRotationResult::InvalidRequest;
  std::thread rotate_thread([&] {
   rotate_result=FileRegionHandoffJournalRotation::rotate(
    append_journal,append_writer,append_new,101,append_checkpoints,append_sealed,
    blocking_manifests,append_lock);
  });
  while(!manifest_entered.load(std::memory_order_acquire)) std::this_thread::yield();

  std::atomic<bool> append_started{false},append_finished{false},append_succeeded{false};
  RegionHandoffJournalRecord concurrent_record;
  concurrent_record.transfer_id=10002;concurrent_record.region={7};
  concurrent_record.source={10};concurrent_record.target={20};concurrent_record.source_epoch=12;
  std::thread append_thread([&] {
   append_started.store(true,std::memory_order_release);
   append_succeeded.store(append_journal.append(append_writer,concurrent_record,&append_lock),
                          std::memory_order_release);
   append_finished.store(true,std::memory_order_release);
  });
  while(!append_started.load(std::memory_order_acquire)) std::this_thread::yield();
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  check(!append_finished.load(std::memory_order_acquire),
        "concurrent append waits while rotation owns the local transaction");
  allow_manifest_commit.store(true,std::memory_order_release);
  rotate_thread.join();
  append_thread.join();
  check(rotate_result==FileRegionHandoffJournalRotationResult::Durable&&
        append_succeeded.load(std::memory_order_acquire),
        "racing append completes after the generation switch");
  RegionHandoffJournalLogSegment old_image,new_image;
  check(append_old.load(100,0,old_image,append_lock)==
         FileRegionHandoffJournalLoadResult::Loaded&&old_image.records.size()==1&&
        append_new.load(101,1,new_image,append_lock)==
         FileRegionHandoffJournalLoadResult::Loaded&&new_image.records.size()==1&&
        new_image.records.front().transfer_id==10002,
        "append racing rotation is written only to the committed new segment");
  RegionHandoffJournal restarted;
  check(FileRegionHandoffJournalGenerationRecovery::recover_active(
   restarted,append_manifests,append_checkpoints,append_sealed,append_new,append_lock)==
   RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
   restarted.next_sequence()==3&&
   restarted.latest(10001,{7},{10},{20},12).has_value()&&
   restarted.latest(10002,{7},{10},{20},12).has_value(),
   "restart recovery retains both pre-rotation and racing append records");
 }
 std::error_code rotation_append_cleanup_error;
 std::filesystem::remove_all(rotation_append_root,rotation_append_cleanup_error);
 check(!rotation_append_cleanup_error,"remove append-versus-rotation test directory");


 // Destructive maintenance requires a strict active/previous manifest snapshot.
 const auto strict_manifest_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-strict-manifest-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCoordinationLock strict_lock(strict_manifest_root/"journal.lock");
  check(strict_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for strict maintenance manifest snapshot");
  FileRegionHandoffJournalManifestStore strict_store(strict_manifest_root/"manifests");
  RegionHandoffJournalManifest active{2,52,62,7,101,202};
  check(strict_store.publish(active,strict_lock)==RegionHandoffJournalManifestStoreResult::Durable,
        "publish active manifest for strict maintenance snapshot");
  std::optional<RegionHandoffJournalManifest> loaded_active,loaded_previous;
  check(strict_store.load_for_maintenance(loaded_active,loaded_previous,strict_lock)==
          RegionHandoffJournalManifestMaintenanceLoadResult::Loaded&&
        loaded_active&&loaded_active->generation==2&&!loaded_previous,
        "strict maintenance snapshot accepts valid active manifest without previous");
  const auto previous_path=strict_manifest_root/"manifests"/"manifest.previous.dwhm";
  {
   std::ofstream corrupt_previous(previous_path,std::ios::binary|std::ios::trunc);
   const char damage[]={'D','W','H','M'};
   corrupt_previous.write(damage,sizeof(damage));
  }
  check(strict_store.load_for_maintenance(loaded_active,loaded_previous,strict_lock)==
          RegionHandoffJournalManifestMaintenanceLoadResult::InvalidData&&
        !loaded_active&&!loaded_previous,
        "strict maintenance snapshot rejects corrupt previous instead of silently skipping it");
  std::error_code remove_previous_error;
  std::filesystem::remove(previous_path,remove_previous_error);
  check(!remove_previous_error,"remove corrupt previous manifest fixture");
  std::error_code remove_active_error;
  std::filesystem::remove(strict_manifest_root/"manifests"/"manifest.active.dwhm",remove_active_error);
  check(!remove_active_error,"remove active manifest fixture");
  check(strict_store.load_for_maintenance(loaded_active,loaded_previous,strict_lock)==
          RegionHandoffJournalManifestMaintenanceLoadResult::MissingActive,
        "strict maintenance snapshot refuses previous-only state");
 }
 std::error_code strict_manifest_cleanup_error;
 std::filesystem::remove_all(strict_manifest_root,strict_manifest_cleanup_error);
 check(!strict_manifest_cleanup_error,"remove strict manifest snapshot test directory");


 // Migrate a validated legacy v1 file without rewriting or deleting its source.
 const auto v1_migration_root=std::filesystem::temp_directory_path()/
  ("dwe-handoff-v1-migration-"+std::to_string(
   std::chrono::steady_clock::now().time_since_epoch().count()));
 {
  FileRegionHandoffJournalCoordinationLock migration_lock(v1_migration_root/"journal.lock");
  check(migration_lock.lock()==FileRegionHandoffJournalLockResult::Acquired,
        "acquire lock for non-destructive v1 migration");
  FileRegionHandoffJournalStore legacy_store(v1_migration_root/"legacy.dwhj");
  FileRegionHandoffJournalActiveSegmentStore placeholder_active(
   v1_migration_root/"placeholder-active.dwhl");
  FileRegionHandoffJournalActiveSegmentStore migrated_active(
   v1_migration_root/"active-501.dwhl");
  FileRegionHandoffJournalCheckpointStore migration_checkpoints(v1_migration_root/"checkpoints");
  FileRegionHandoffJournalLogSegmentStore migration_sealed(v1_migration_root/"sealed");
  FileRegionHandoffJournalManifestStore migration_manifests(v1_migration_root/"manifests");
  FileRegionHandoffJournalActiveSegmentAdapter migration_writer(
   placeholder_active,500,0,migration_lock);
  RegionHandoffJournal migration_journal;
  RegionHandoffJournalRecord legacy_record;
  legacy_record.transfer_id=50101;legacy_record.region={7};legacy_record.source={10};
  legacy_record.target={20};legacy_record.source_epoch=12;
  check(migration_journal.append(legacy_store,legacy_record,&migration_lock),
        "write initial record to legacy v1 journal");
  std::vector<std::vector<std::uint8_t>> legacy_before;
  check(legacy_store.read_all(legacy_before)&&legacy_before.size()==1,
        "capture original v1 journal before migration");
  const auto migration_result=FileRegionHandoffJournalV1Migration::migrate(
   migration_journal,legacy_store,migration_writer,migrated_active,501,
   migration_checkpoints,migration_sealed,migration_manifests,migration_lock);
  check(migration_result==FileRegionHandoffJournalV1MigrationResult::Durable&&
        migration_journal.next_sequence()==2&&
        migration_journal.checkpoint_base_sequence()==1&&
        migration_journal.latest(50101,{7},{10},{20},12).has_value(),
        "publish generation and re-anchor journal at validated v1 checkpoint");
  std::vector<std::vector<std::uint8_t>> legacy_after;
  check(legacy_store.read_all(legacy_after)&&legacy_after==legacy_before,
        "leave original v1 journal byte-for-byte unchanged after migration");
  RegionHandoffJournalRecord post_migration_record;
  post_migration_record.transfer_id=50102;post_migration_record.region={7};
  post_migration_record.source={10};post_migration_record.target={20};
  post_migration_record.source_epoch=12;
  check(migration_journal.append(migration_writer,post_migration_record,&migration_lock),
        "append new record to migrated mutable generation");
  RegionHandoffJournal restarted_after_migration;
  check(FileRegionHandoffJournalGenerationRecovery::recover_active(
   restarted_after_migration,migration_manifests,migration_checkpoints,migration_sealed,
   migrated_active,migration_lock)==RegionHandoffJournalGenerationRecoveryResult::RecoveredActive&&
   restarted_after_migration.next_sequence()==3&&
   restarted_after_migration.latest(50101,{7},{10},{20},12).has_value()&&
   restarted_after_migration.latest(50102,{7},{10},{20},12).has_value(),
   "recover migrated checkpoint plus post-migration active suffix");
 }
 std::error_code v1_migration_cleanup_error;
 std::filesystem::remove_all(v1_migration_root,v1_migration_cleanup_error);
 check(!v1_migration_cleanup_error,"remove v1 migration test directory");

 if(failures)std::cerr<<failures<<" failure(s)\n";else std::cout<<"Region handoff journal tests: PASS\n";
 return failures?1:0;
}
