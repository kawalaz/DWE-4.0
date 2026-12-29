#pragma once
#include "dwe/world/WorldReplication.h"
#include "dwe/world/FileRegionHandoffJournalCoordinationLock.h"
#include <algorithm>
#include <cstdint>
#include <map>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

namespace dwe::world {
enum class RegionHandoffJournalEvent : std::uint8_t {
    Begun=1, SnapshotStaged, SourceFrozen, FinalDeltaSealed,
    AuthorityCommitIntent, AuthorityCommitted, Activated, Aborted, ReconciliationRequired,
    SourceFreezeIntent=10, AbortIntent=11, ActivationIntent=12
};
struct RegionHandoffJournalRecord {
    std::uint64_t sequence{0}, transfer_id{0};
    RegionID region{}; ServerID source{}, target{};
    std::uint64_t source_epoch{0};
    RegionHandoffJournalEvent event{RegionHandoffJournalEvent::Begun};
    std::uint64_t snapshot_sequence{0}, final_delta_sequence{0};
};
namespace region_handoff_journal_detail {
inline constexpr std::uint32_t magic=0x4457484A; // DWHJ
inline constexpr std::size_t encoded_bytes=88;
inline void put32(std::vector<std::uint8_t>& o,std::uint32_t v){for(int s=24;s>=0;s-=8)o.push_back(std::uint8_t(v>>s));}
inline void put64(std::vector<std::uint8_t>& o,std::uint64_t v){for(int s=56;s>=0;s-=8)o.push_back(std::uint8_t(v>>s));}
inline bool get32(std::span<const std::uint8_t> b,std::size_t& p,std::uint32_t& v){if(p>b.size()||b.size()-p<4)return false;v=0;for(int i=0;i<4;++i)v=(v<<8)|b[p++];return true;}
inline bool get64(std::span<const std::uint8_t> b,std::size_t& p,std::uint64_t& v){if(p>b.size()||b.size()-p<8)return false;v=0;for(int i=0;i<8;++i)v=(v<<8)|b[p++];return true;}
inline std::uint64_t checksum(std::span<const std::uint8_t> b) noexcept {std::uint64_t h=14695981039346656037ull;for(auto v:b){h^=v;h*=1099511628211ull;}return h;}
inline auto key(const RegionHandoffJournalRecord& r){return std::tuple{r.transfer_id,r.region.value,r.source.value,r.target.value,r.source_epoch};}
inline bool valid(const RegionHandoffJournalRecord& r) noexcept {
    const auto e=static_cast<std::uint8_t>(r.event);
    if(!r.sequence||!r.transfer_id||!r.region||!r.source||!r.target||r.source==r.target||!r.source_epoch||e<1||e>12)return false;
    if(r.event==RegionHandoffJournalEvent::Begun)return !r.snapshot_sequence&&!r.final_delta_sequence;
    if(r.event==RegionHandoffJournalEvent::AbortIntent||r.event==RegionHandoffJournalEvent::Aborted||r.event==RegionHandoffJournalEvent::ReconciliationRequired)
        return !r.final_delta_sequence||(r.snapshot_sequence&&r.final_delta_sequence>=r.snapshot_sequence);
    if(!r.snapshot_sequence)return false;
    if(r.event==RegionHandoffJournalEvent::SnapshotStaged||r.event==RegionHandoffJournalEvent::SourceFreezeIntent||r.event==RegionHandoffJournalEvent::SourceFrozen)return !r.final_delta_sequence;
    return r.final_delta_sequence>=r.snapshot_sequence;
}
inline bool progress_consistent(const RegionHandoffJournalRecord& previous,
                                const RegionHandoffJournalRecord& next) noexcept {
    // Once a milestone sequence is recorded it is immutable. A final delta
    // becomes known only when its sealing event is durably journaled.
    if (previous.snapshot_sequence &&
        next.snapshot_sequence != previous.snapshot_sequence) return false;
    if (previous.final_delta_sequence &&
        next.final_delta_sequence != previous.final_delta_sequence) return false;
    if (!previous.final_delta_sequence && next.final_delta_sequence &&
        next.event != RegionHandoffJournalEvent::FinalDeltaSealed) return false;
    return true;
}
inline bool follows(RegionHandoffJournalEvent a,RegionHandoffJournalEvent b) noexcept {
    using E=RegionHandoffJournalEvent;
    switch(a){
    case E::Begun:return b==E::SnapshotStaged||b==E::AbortIntent||b==E::Aborted||b==E::ReconciliationRequired;
    case E::SnapshotStaged:return b==E::SourceFreezeIntent||b==E::SourceFrozen||b==E::AbortIntent||b==E::Aborted||b==E::ReconciliationRequired;
    case E::SourceFreezeIntent:return b==E::SourceFrozen||b==E::AbortIntent||b==E::Aborted||b==E::ReconciliationRequired;
    case E::SourceFrozen:return b==E::FinalDeltaSealed||b==E::AbortIntent||b==E::Aborted||b==E::ReconciliationRequired;
    case E::FinalDeltaSealed:return b==E::AuthorityCommitIntent||b==E::AbortIntent||b==E::Aborted||b==E::ReconciliationRequired;
    case E::AuthorityCommitIntent:return b==E::AuthorityCommitted||b==E::ReconciliationRequired;
    case E::AuthorityCommitted:return b==E::ActivationIntent||b==E::Activated||b==E::ReconciliationRequired;
    case E::ActivationIntent:return b==E::Activated||b==E::ReconciliationRequired;
    case E::AbortIntent:return b==E::Aborted||b==E::ReconciliationRequired;
    default:return false;
    }
}
}
class RegionHandoffJournalCodec {
public:
 static std::optional<std::vector<std::uint8_t>> encode(const RegionHandoffJournalRecord& r){
    using namespace region_handoff_journal_detail;if(!valid(r))return std::nullopt;
    std::vector<std::uint8_t> o;o.reserve(encoded_bytes);put32(o,magic);o.push_back(1);o.insert(o.end(),3,0);
    put64(o,r.sequence);put64(o,r.transfer_id);put64(o,r.region.value);put64(o,r.source.value);
    put64(o,r.target.value);put64(o,r.source_epoch);o.push_back(static_cast<std::uint8_t>(r.event));
    o.insert(o.end(),7,0);put64(o,r.snapshot_sequence);put64(o,r.final_delta_sequence);put64(o,checksum(o));return o;
 }
 static bool decode(std::span<const std::uint8_t> b,RegionHandoffJournalRecord& out){
    using namespace region_handoff_journal_detail;if(b.size()!=encoded_bytes)return false;
    const auto sum_pos=b.size()-8;std::size_t p=sum_pos;std::uint64_t sum{};
    if(!get64(b,p,sum)||sum!=checksum(b.first(sum_pos)))return false;
    p=0;std::uint32_t m{};if(!get32(b,p,m)||m!=magic||b[p++]!=1||b[p++]||b[p++]||b[p++])return false;
    RegionHandoffJournalRecord r;
    if(!get64(b,p,r.sequence)||!get64(b,p,r.transfer_id)||!get64(b,p,r.region.value)||
       !get64(b,p,r.source.value)||!get64(b,p,r.target.value)||!get64(b,p,r.source_epoch)||p>=b.size())return false;
    r.event=static_cast<RegionHandoffJournalEvent>(b[p++]);
    for(int i=0;i<7;++i)if(p>=b.size()||b[p++])return false;
    if(!get64(b,p,r.snapshot_sequence)||!get64(b,p,r.final_delta_sequence)||p!=sum_pos||!valid(r))return false;
    out=r;return true;
 }
};
// A checkpoint is a validated recovery base, not a replayable event history.
struct RegionHandoffJournalCheckpoint {
 std::uint64_t generation{0};
 std::uint64_t last_global_sequence{0};
 std::vector<RegionHandoffJournalRecord> latest_records;
};
class RegionHandoffJournalCheckpointCodec {
 static constexpr std::uint32_t checkpoint_magic=0x44574843; // DWHC
 static constexpr std::uint32_t checkpoint_version=1;
 static constexpr std::size_t header_bytes=32;
 static constexpr std::size_t trailer_bytes=8;
 static bool validate_records(std::uint64_t last_sequence,
                              const std::vector<RegionHandoffJournalRecord>& records) {
    if ((last_sequence==0) != records.empty()) return false;
    std::set<std::uint64_t> sequences;
    std::uint64_t maximum_sequence=0;
    std::uint64_t previous_id=0;
    bool first=true;
    for (const auto& record:records) {
      if (!region_handoff_journal_detail::valid(record) ||
          record.sequence>last_sequence ||
          (!first && record.transfer_id<=previous_id) ||
          !sequences.insert(record.sequence).second) return false;
      first=false;previous_id=record.transfer_id;
      if (record.sequence>maximum_sequence) maximum_sequence=record.sequence;
    }
    return last_sequence==0 || maximum_sequence==last_sequence;
 }
public:
 static bool validate(const RegionHandoffJournalCheckpoint& checkpoint) {
    return checkpoint.generation!=0 &&
           validate_records(checkpoint.last_global_sequence,checkpoint.latest_records);
 }
 static std::optional<std::vector<std::uint8_t>> encode(
     const RegionHandoffJournalCheckpoint& checkpoint) {
    if (!checkpoint.generation) return std::nullopt;
    auto records=checkpoint.latest_records;
    std::sort(records.begin(),records.end(),[](const auto& a,const auto& b){
      return a.transfer_id<b.transfer_id;
    });
    if (!validate_records(checkpoint.last_global_sequence,records)) return std::nullopt;
    constexpr auto record_bytes=region_handoff_journal_detail::encoded_bytes;
    const auto maximum=std::vector<std::uint8_t>{}.max_size();
    if (records.size()>(maximum-header_bytes-trailer_bytes)/record_bytes) return std::nullopt;
    std::vector<std::uint8_t> bytes;
    bytes.reserve(header_bytes+records.size()*record_bytes+trailer_bytes);
    region_handoff_journal_detail::put32(bytes,checkpoint_magic);
    region_handoff_journal_detail::put32(bytes,checkpoint_version);
    region_handoff_journal_detail::put64(bytes,checkpoint.generation);
    region_handoff_journal_detail::put64(bytes,checkpoint.last_global_sequence);
    region_handoff_journal_detail::put64(bytes,static_cast<std::uint64_t>(records.size()));
    for (const auto& record:records) {
      auto encoded=RegionHandoffJournalCodec::encode(record);
      if (!encoded) return std::nullopt;
      bytes.insert(bytes.end(),encoded->begin(),encoded->end());
    }
    region_handoff_journal_detail::put64(bytes,region_handoff_journal_detail::checksum(bytes));
    return bytes;
 }
 static bool decode(std::span<const std::uint8_t> bytes,
                    RegionHandoffJournalCheckpoint& out) {
    constexpr auto record_bytes=region_handoff_journal_detail::encoded_bytes;
    if (bytes.size()<header_bytes+trailer_bytes) return false;
    const auto payload_bytes=bytes.size()-header_bytes-trailer_bytes;
    if (payload_bytes%record_bytes) return false;
    std::size_t checksum_position=bytes.size()-trailer_bytes;
    std::size_t checksum_cursor=checksum_position;
    std::uint64_t stored_checksum{};
    if (!region_handoff_journal_detail::get64(bytes,checksum_cursor,stored_checksum) ||
        stored_checksum!=region_handoff_journal_detail::checksum(bytes.first(checksum_position))) return false;
    std::size_t position=0;
    std::uint32_t magic{},version{};
    std::uint64_t generation{},last_sequence{},count{};
    if (!region_handoff_journal_detail::get32(bytes,position,magic) || magic!=checkpoint_magic ||
        !region_handoff_journal_detail::get32(bytes,position,version) || version!=checkpoint_version ||
        !region_handoff_journal_detail::get64(bytes,position,generation) || !generation ||
        !region_handoff_journal_detail::get64(bytes,position,last_sequence) ||
        !region_handoff_journal_detail::get64(bytes,position,count) ||
        count!=payload_bytes/record_bytes) return false;
    RegionHandoffJournalCheckpoint decoded;
    decoded.generation=generation;
    decoded.last_global_sequence=last_sequence;
    decoded.latest_records.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i=0;i<count;++i) {
      RegionHandoffJournalRecord record;
      if (!RegionHandoffJournalCodec::decode(bytes.subspan(position,record_bytes),record)) return false;
      decoded.latest_records.push_back(record);
      position+=record_bytes;
    }
    if (position!=checksum_position ||
        !validate_records(decoded.last_global_sequence,decoded.latest_records)) return false;
    out=std::move(decoded);
    return true;
 }
};

enum class RegionHandoffJournalRecoveryIssue : std::uint8_t { None, StoreReadFailed, CorruptRecord, SequenceDiscontinuity, TransferIdentityConflict, InvalidProgression, InvalidCheckpoint };
enum class RegionHandoffJournalAppendResult : std::uint8_t {
 Durable,       // The complete record is durable.
 NotWritten,    // The adapter guarantees no bytes from this record were appended.
 Indeterminate, // The record may or may not be durable; recovery is mandatory.
 LockNotHeld    // A required journal-wide coordination lock was not supplied/owned.
};
// Durable requires the adapter's required flush. NotWritten must guarantee no partial append.
// Indeterminate covers ambiguous I/O/flush failures. read_all preserves order and reports damage.
class FileRegionHandoffJournalCoordinationLock;
class IRegionHandoffJournalStore {
public:
 virtual ~IRegionHandoffJournalStore()=default;
 virtual RegionHandoffJournalAppendResult append_and_flush(
     std::span<const std::uint8_t>,
     const FileRegionHandoffJournalCoordinationLock* coordination_lock=nullptr)=0;
 virtual bool read_all(std::vector<std::vector<std::uint8_t>>&) =0;
};
// Validates history only. It never replays callbacks, mutates authority, or persists snapshot bytes.
class RegionHandoffJournal {
 using Key=std::tuple<std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t>;
 std::map<Key,RegionHandoffJournalRecord> latest_;
 std::uint64_t next_{1};
 std::optional<RegionHandoffJournalCheckpoint> checkpoint_base_;
 bool recovery_required_{false};
 bool generation_recovery_required_{false};
 RegionHandoffJournalRecoveryIssue recovery_issue_{RegionHandoffJournalRecoveryIssue::None};
 std::size_t failed_record_index_{0};
 std::uint64_t failed_sequence_{0};
public:
 bool recover_from_checkpoint(const RegionHandoffJournalCheckpoint& checkpoint,
                            IRegionHandoffJournalStore& suffix_store) {
    latest_.clear(); next_=1; checkpoint_base_.reset();
    recovery_required_=true; recovery_issue_=RegionHandoffJournalRecoveryIssue::None;
    failed_record_index_=0; failed_sequence_=0;
    if (!RegionHandoffJournalCheckpointCodec::validate(checkpoint) ||
        checkpoint.last_global_sequence==std::numeric_limits<std::uint64_t>::max()) {
      recovery_issue_=RegionHandoffJournalRecoveryIssue::InvalidCheckpoint;
      return false;
    }
    std::map<Key,RegionHandoffJournalRecord> rebuilt;
    std::map<std::uint64_t,Key> transfer_identities;
    for (const auto& record:checkpoint.latest_records) {
      const auto k=region_handoff_journal_detail::key(record);
      if (!transfer_identities.emplace(record.transfer_id,k).second ||
          !rebuilt.emplace(k,record).second) {
        recovery_issue_=RegionHandoffJournalRecoveryIssue::InvalidCheckpoint;
        return false;
      }
    }
    std::vector<std::vector<std::uint8_t>> bytes;
    if (!suffix_store.read_all(bytes)) {
      recovery_issue_=RegionHandoffJournalRecoveryIssue::StoreReadFailed;
      return false;
    }
    std::uint64_t expected=checkpoint.last_global_sequence+1;
    for (std::size_t index=0;index<bytes.size();++index) {
      RegionHandoffJournalRecord record;
      if (!RegionHandoffJournalCodec::decode(bytes[index],record)) {
        recovery_issue_=RegionHandoffJournalRecoveryIssue::CorruptRecord;
        failed_record_index_=index+1;failed_sequence_=0;
        return false;
      }
      failed_record_index_=index+1;failed_sequence_=record.sequence;
      if (record.sequence!=expected || expected==std::numeric_limits<std::uint64_t>::max()) {
        recovery_issue_=RegionHandoffJournalRecoveryIssue::SequenceDiscontinuity;
        return false;
      }
      ++expected;
      const auto k=region_handoff_journal_detail::key(record);
      const auto [identity,inserted]=transfer_identities.emplace(record.transfer_id,k);
      if (!inserted && identity->second!=k) {
        recovery_issue_=RegionHandoffJournalRecoveryIssue::TransferIdentityConflict;
        return false;
      }
      auto previous=rebuilt.find(k);
      if (previous==rebuilt.end()) {
        if (record.event!=RegionHandoffJournalEvent::Begun) {
          recovery_issue_=RegionHandoffJournalRecoveryIssue::InvalidProgression;
          return false;
        }
      } else if (!region_handoff_journal_detail::follows(previous->second.event,record.event) ||
                 !region_handoff_journal_detail::progress_consistent(previous->second,record)) {
        recovery_issue_=RegionHandoffJournalRecoveryIssue::InvalidProgression;
        return false;
      }
      rebuilt[k]=record;
    }
    latest_=std::move(rebuilt);next_=expected;recovery_required_=false;
    generation_recovery_required_=false;
    recovery_issue_=RegionHandoffJournalRecoveryIssue::None;
    failed_record_index_=0;failed_sequence_=0;
    checkpoint_base_=checkpoint;
    return true;
 }
 bool recover(IRegionHandoffJournalStore& store){
    // A generation-level ambiguity cannot be resolved by replaying the old
    // adapter as a legacy sequence-1 journal. Only checkpoint/manifest-backed
    // recovery may clear this stronger fence.
    if (generation_recovery_required_) return false;
    checkpoint_base_.reset();
    // Never leave records from an earlier successful recovery visible when a
    // later read or validation fails. A failed recovery exposes no trusted state.
    latest_.clear(); next_=1;
    recovery_required_=true; recovery_issue_=RegionHandoffJournalRecoveryIssue::None; failed_record_index_=0; failed_sequence_=0;
    std::vector<std::vector<std::uint8_t>> bytes;
    if(!store.read_all(bytes)){recovery_issue_=RegionHandoffJournalRecoveryIssue::StoreReadFailed;return false;}
    std::map<Key,RegionHandoffJournalRecord> rebuilt;
    std::map<std::uint64_t,Key> transfer_identities;
    std::uint64_t expected=1;
    for(std::size_t index=0;index<bytes.size();++index){
      const auto& b=bytes[index];
      RegionHandoffJournalRecord r;
      if(!RegionHandoffJournalCodec::decode(b,r)){
        recovery_issue_=RegionHandoffJournalRecoveryIssue::CorruptRecord;
        failed_record_index_=index+1;
        failed_sequence_=0; // A malformed record has no trusted sequence value.
        return false;
      }
      failed_record_index_=index+1;failed_sequence_=r.sequence;
      if(r.sequence!=expected||expected==std::numeric_limits<std::uint64_t>::max()){recovery_issue_=RegionHandoffJournalRecoveryIssue::SequenceDiscontinuity;return false;}
      ++expected;
      const auto k=region_handoff_journal_detail::key(r);
      const auto [identity,inserted]=transfer_identities.emplace(r.transfer_id,k);
      if(!inserted&&identity->second!=k){recovery_issue_=RegionHandoffJournalRecoveryIssue::TransferIdentityConflict;return false;}
      auto it=rebuilt.find(k);
      if(it==rebuilt.end()){if(r.event!=RegionHandoffJournalEvent::Begun){recovery_issue_=RegionHandoffJournalRecoveryIssue::InvalidProgression;return false;}}
      else if(!region_handoff_journal_detail::follows(it->second.event,r.event)||!region_handoff_journal_detail::progress_consistent(it->second,r)){recovery_issue_=RegionHandoffJournalRecoveryIssue::InvalidProgression;return false;}
      rebuilt[k]=r;
    }
    latest_=std::move(rebuilt);next_=expected;recovery_required_=false;recovery_issue_=RegionHandoffJournalRecoveryIssue::None;failed_record_index_=0;failed_sequence_=0;return true;
 }
 bool append(IRegionHandoffJournalStore& store,RegionHandoffJournalRecord r,
             const FileRegionHandoffJournalCoordinationLock* coordination_lock=nullptr){
    // Keep local append/rotation transactions mutually exclusive in this
    // process. Cross-process exclusion remains the OS coordination lock.
    std::optional<std::unique_lock<std::recursive_mutex>> local_transaction;
    if (coordination_lock)
      local_transaction.emplace(coordination_lock->acquire_local_transaction());
    // A caller holding the journal-wide lock may be a different process than
    // the one that last appended. Rebuild from durable storage while the lock
    // is held so this instance never appends using a stale global sequence or
    // stale transfer-identity map.
    // An indeterminate append/rotation requires explicit recovery. Do not clear
    // this fence by replaying a possibly stale writer before checking it.
    if(recovery_required_)return false;
    if(coordination_lock && coordination_lock->owns_lock()) {
      if (checkpoint_base_) {
        const auto base = *checkpoint_base_;
        if (!recover_from_checkpoint(base,store)) return false;
      } else if (!recover(store)) return false;
    }
    if(next_==std::numeric_limits<std::uint64_t>::max())return false;
    r.sequence=next_;if(!region_handoff_journal_detail::valid(r))return false;
    const auto k=region_handoff_journal_detail::key(r);
    for(const auto& [existing_key,record]:latest_){
      (void)record;
      if(std::get<0>(existing_key)==r.transfer_id&&existing_key!=k)return false;
    }
    auto it=latest_.find(k);
    if(it==latest_.end()){if(r.event!=RegionHandoffJournalEvent::Begun)return false;}
    else if(!region_handoff_journal_detail::follows(it->second.event,r.event)||
            !region_handoff_journal_detail::progress_consistent(it->second,r))return false;
    auto bytes=RegionHandoffJournalCodec::encode(r);if(!bytes)return false;
    const auto result=store.append_and_flush(*bytes,coordination_lock);
    if(result==RegionHandoffJournalAppendResult::Indeterminate){recovery_required_=true;return false;}
    if(result!=RegionHandoffJournalAppendResult::Durable)return false;
    latest_[k]=r;++next_;return true;
 }
 std::optional<RegionHandoffJournalRecord> latest(std::uint64_t id,RegionID region,ServerID source,ServerID target,std::uint64_t epoch)const{
    Key k{id,region.value,source.value,target.value,epoch};auto it=latest_.find(k);
    return it==latest_.end()?std::nullopt:std::optional<RegionHandoffJournalRecord>(it->second);
 }
 std::vector<RegionHandoffJournalRecord> latest_records() const {
    std::vector<RegionHandoffJournalRecord> records;
    records.reserve(latest_.size());
    for (const auto& [key, record] : latest_) { (void)key; records.push_back(record); }
    return records;
 }
 // Capture only while the caller owns the same cross-process lock used by
 // append and generation publication. The owner thread must still quiesce local
 // appends for the duration of this call. Terminal transfer identities are retained.
 std::optional<RegionHandoffJournalCheckpoint> create_checkpoint(
     std::uint64_t generation,
     IRegionHandoffJournalStore& store,
     const FileRegionHandoffJournalCoordinationLock& coordination_lock) {
    // Refresh while the caller owns the journal-wide lock. Another process may
    // have appended since this instance last recovered; capturing the local
    // cache alone could publish a checkpoint that silently omits those records.
    if (!coordination_lock.owns_lock() || generation == 0) return std::nullopt;
    if (checkpoint_base_) {
      const auto base = *checkpoint_base_;
      if (!recover_from_checkpoint(base,store)) return std::nullopt;
    } else if (!recover(store)) return std::nullopt;
    if (next_ == 0) return std::nullopt;
    RegionHandoffJournalCheckpoint checkpoint;
    checkpoint.generation = generation;
    checkpoint.last_global_sequence = next_ - 1;
    checkpoint.latest_records = latest_records();
    if (!RegionHandoffJournalCheckpointCodec::validate(checkpoint)) return std::nullopt;
    return checkpoint;
 }
 std::uint64_t next_sequence()const noexcept{return next_;}
 void require_recovery() noexcept {
    recovery_required_=true;
    generation_recovery_required_=true;
 }
 bool generation_recovery_required()const noexcept{return generation_recovery_required_;}
 std::optional<std::uint64_t> checkpoint_base_sequence()const noexcept {
    if (!checkpoint_base_) return std::nullopt;
    return checkpoint_base_->last_global_sequence;
 }
 bool recovery_required()const noexcept{return recovery_required_;}
 RegionHandoffJournalRecoveryIssue recovery_issue()const noexcept{return recovery_issue_;}
 std::size_t failed_record_index()const noexcept{return failed_record_index_;}
 std::uint64_t failed_sequence()const noexcept{return failed_sequence_;}
 std::size_t transfer_count()const noexcept{return latest_.size();}
};
} // namespace dwe::world
