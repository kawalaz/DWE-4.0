#pragma once
#include "dwe/world/WorldReplication.h"
#include <cstdint>
#include <map>
#include <limits>
#include <optional>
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
enum class RegionHandoffJournalRecoveryIssue : std::uint8_t { None, StoreReadFailed, CorruptRecord, SequenceDiscontinuity, TransferIdentityConflict, InvalidProgression };
enum class RegionHandoffJournalAppendResult : std::uint8_t {
 Durable,       // The complete record is durable.
 NotWritten,    // The adapter guarantees no bytes from this record were appended.
 Indeterminate  // The record may or may not be durable; recovery is mandatory.
};
// Durable requires the adapter's required flush. NotWritten must guarantee no partial append.
// Indeterminate covers ambiguous I/O/flush failures. read_all preserves order and reports damage.
class IRegionHandoffJournalStore {
public:
 virtual ~IRegionHandoffJournalStore()=default;
 virtual RegionHandoffJournalAppendResult append_and_flush(std::span<const std::uint8_t>)=0;
 virtual bool read_all(std::vector<std::vector<std::uint8_t>>&) =0;
};
// Validates history only. It never replays callbacks, mutates authority, or persists snapshot bytes.
class RegionHandoffJournal {
 using Key=std::tuple<std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t,std::uint64_t>;
 std::map<Key,RegionHandoffJournalRecord> latest_;
 std::uint64_t next_{1};
 bool recovery_required_{false};
 RegionHandoffJournalRecoveryIssue recovery_issue_{RegionHandoffJournalRecoveryIssue::None};
 std::size_t failed_record_index_{0};
 std::uint64_t failed_sequence_{0};
public:
 bool recover(IRegionHandoffJournalStore& store){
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
 bool append(IRegionHandoffJournalStore& store,RegionHandoffJournalRecord r){
    if(recovery_required_)return false;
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
    const auto result=store.append_and_flush(*bytes);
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
 std::uint64_t next_sequence()const noexcept{return next_;}
 bool recovery_required()const noexcept{return recovery_required_;}
 RegionHandoffJournalRecoveryIssue recovery_issue()const noexcept{return recovery_issue_;}
 std::size_t failed_record_index()const noexcept{return failed_record_index_;}
 std::uint64_t failed_sequence()const noexcept{return failed_sequence_;}
 std::size_t transfer_count()const noexcept{return latest_.size();}
};
} // namespace dwe::world
