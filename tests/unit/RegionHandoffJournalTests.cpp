#include "dwe/world/RegionHandoffJournal.h"
#include <iostream>
using namespace dwe::world;
class MemoryStore final:public IRegionHandoffJournalStore{
public:
 bool append_and_flush(std::span<const std::uint8_t> b)override{if(fail)return false;records.emplace_back(b.begin(),b.end());return true;}
 bool read_all(std::vector<std::vector<std::uint8_t>>& out)override{out=records;return true;}
 std::vector<std::vector<std::uint8_t>> records;bool fail{false};
};
int main(){
 int failures=0;auto check=[&](bool v,const char* m){if(!v){std::cerr<<"FAIL: "<<m<<'\n';++failures;}};
 MemoryStore store;RegionHandoffJournal journal;RegionHandoffJournalRecord r;
 r.transfer_id=9001;r.region={7};r.source={10};r.target={20};r.source_epoch=12;
 check(journal.append(store,r),"append begin");
 auto snapshot=r;snapshot.event=RegionHandoffJournalEvent::SnapshotStaged;snapshot.snapshot_sequence=40;
 check(journal.append(store,snapshot),"append snapshot milestone");
 auto frozen=snapshot;frozen.event=RegionHandoffJournalEvent::SourceFrozen;check(journal.append(store,frozen),"append freeze");
 auto sealed=frozen;sealed.event=RegionHandoffJournalEvent::FinalDeltaSealed;sealed.final_delta_sequence=44;
 check(journal.append(store,sealed),"append final delta seal");
 auto intent=sealed;intent.event=RegionHandoffJournalEvent::AuthorityCommitIntent;check(journal.append(store,intent),"append commit intent");
 auto committed=intent;committed.event=RegionHandoffJournalEvent::AuthorityCommitted;check(journal.append(store,committed),"append authority committed");
 auto active=committed;active.event=RegionHandoffJournalEvent::Activated;check(journal.append(store,active),"append activation");
 RegionHandoffJournal recovered;check(recovered.recover(store),"recover journal");
 auto latest=recovered.latest(9001,{7},{10},{20},12);
 check(latest&&latest->event==RegionHandoffJournalEvent::Activated&&latest->final_delta_sequence==44,"restore latest transfer milestone");
 check(recovered.next_sequence()==journal.next_sequence(),"restore global sequence");
 MemoryStore failed;failed.fail=true;RegionHandoffJournal no_advance;
 check(!no_advance.append(failed,r)&&no_advance.next_sequence()==1&&no_advance.transfer_count()==0,"failed flush does not advance state");
 auto damaged=store;damaged.records.front().back()^=1;RegionHandoffJournal bad;
 check(!bad.recover(damaged),"reject checksum damage");
 MemoryStore invalid;RegionHandoffJournal transitions;check(transitions.append(invalid,r),"seed legal begin");
 auto skipped=r;skipped.event=RegionHandoffJournalEvent::AuthorityCommitted;skipped.snapshot_sequence=1;
 check(!transitions.append(invalid,skipped),"reject illegal transition");
 MemoryStore abort_store;RegionHandoffJournal abort_journal;check(abort_journal.append(abort_store,r),"seed abort");
 auto aborted=r;aborted.event=RegionHandoffJournalEvent::Aborted;
 check(abort_journal.append(abort_store,aborted),"allow pre-fence abort without snapshot");
 if(failures)std::cerr<<failures<<" failure(s)\n";else std::cout<<"Region handoff journal tests: PASS\n";
 return failures?1:0;
}
