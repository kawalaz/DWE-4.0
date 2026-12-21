#include "dwe/world/RegionHandoffJournal.h"
#include <iostream>
using namespace dwe::world;
class MemoryStore final:public IRegionHandoffJournalStore{
public:
 RegionHandoffJournalAppendResult append_and_flush(std::span<const std::uint8_t> b)override{
    if(outcome==RegionHandoffJournalAppendResult::NotWritten)return outcome;
    records.emplace_back(b.begin(),b.end());
    return outcome;
 }
 bool read_all(std::vector<std::vector<std::uint8_t>>& out)override{if(!read_ok)return false;out=records;return true;}
 std::vector<std::vector<std::uint8_t>> records;bool read_ok{true};RegionHandoffJournalAppendResult outcome{RegionHandoffJournalAppendResult::Durable};
};
int main(){
 int failures=0;auto check=[&](bool v,const char* m){if(!v){std::cerr<<"FAIL: "<<m<<'\n';++failures;}};
 MemoryStore store;RegionHandoffJournal journal;RegionHandoffJournalRecord r;
 r.transfer_id=9001;r.region={7};r.source={10};r.target={20};r.source_epoch=12;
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
 if(failures)std::cerr<<failures<<" failure(s)\n";else std::cout<<"Region handoff journal tests: PASS\n";
 return failures?1:0;
}
