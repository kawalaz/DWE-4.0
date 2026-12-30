#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>
namespace dwe::world {
template<class Tag> struct Id { std::uint64_t value{0}; constexpr explicit operator bool() const noexcept{return value!=0;} friend constexpr bool operator==(Id,Id)=default; };
struct EntityTag;struct WorldTag;struct RegionTag;struct SectorTag;struct CellTag;struct ClientTag;struct ServerTag;
using EntityID=Id<EntityTag>;using WorldID=Id<WorldTag>;using RegionID=Id<RegionTag>;using SectorID=Id<SectorTag>;using CellID=Id<CellTag>;using ClientID=Id<ClientTag>;using ServerID=Id<ServerTag>;
struct EntityHandle {std::uint32_t index{std::numeric_limits<std::uint32_t>::max()},generation{0};friend constexpr bool operator==(EntityHandle,EntityHandle)=default;};
enum class EntityType:std::uint16_t{Unknown,Player,Actor,StaticObject,Destructible,Projectile,Vehicle};
enum class EntityLifecycle:std::uint8_t{Alive,Dormant,PendingDestroy,Destroyed};
struct Vec3{double x{0},y{0},z{0};};
inline double distance_squared(Vec3 a,Vec3 b)noexcept{auto x=a.x-b.x,y=a.y-b.y,z=a.z-b.z;return x*x+y*y+z*z;}
struct EntityState{Vec3 position{},velocity{};std::uint64_t revision{1};EntityLifecycle lifecycle{EntityLifecycle::Alive};};
struct Entity{EntityID id{};EntityHandle handle{};EntityType type{EntityType::Unknown};EntityState state{};WorldID world{};RegionID region{};SectorID sector{};CellID cell{};};
class EntityRegistry{
public:
 EntityID create(EntityType t,WorldID w,RegionID r,Vec3 p={}){Entity e;e.id={next_++};e.handle={static_cast<std::uint32_t>(entities_.size()),1};e.type=t;e.world=w;e.region=r;e.state.position=p;entities_.emplace(e.id.value,e);return e.id;}
 bool destroy(EntityID id){auto i=entities_.find(id.value);if(i==entities_.end())return false;i->second.state.lifecycle=EntityLifecycle::Destroyed;++i->second.state.revision;entities_.erase(i);return true;}
 Entity* find(EntityID id){auto i=entities_.find(id.value);return i==entities_.end()?nullptr:&i->second;}
 const Entity* find(EntityID id)const{auto i=entities_.find(id.value);return i==entities_.end()?nullptr:&i->second;}
 bool update(EntityID id,Vec3 p,Vec3 v={}){auto*e=find(id);if(!e)return false;e->state.position=p;e->state.velocity=v;++e->state.revision;return true;}
 std::size_t size()const noexcept{return entities_.size();}
 std::vector<Entity> snapshot_region(RegionID region)const{std::vector<Entity>out;if(!region)return out;for(const auto&entry:entities_)if(entry.second.region==region)out.push_back(entry.second);std::sort(out.begin(),out.end(),[](const Entity&a,const Entity&b){return a.id.value<b.id.value;});return out;}
private:std::uint64_t next_{1};std::unordered_map<std::uint64_t,Entity> entities_;
};
struct CellCoord{std::int64_t x{},y{},z{};friend bool operator==(CellCoord,CellCoord)=default;};
struct CellCoordHash{std::size_t operator()(CellCoord c)const noexcept{auto m=[](std::uint64_t x){x^=x>>30;x*=0xbf58476d1ce4e5b9ULL;x^=x>>27;x*=0x94d049bb133111ebULL;return x^(x>>31);};return m(c.x)^(m(c.y)<<1)^(m(c.z)<<2);}};
class WorldGrid{
public:
 explicit WorldGrid(double s=100):size_(s){if(!std::isfinite(s)||!(s>0))throw std::invalid_argument("cell size must be finite and positive");}
 CellCoord coordinate(Vec3 p)const{return{to_cell(p.x),to_cell(p.y),to_cell(p.z)};}
 CellID cell_id(Vec3 p)const{return{CellCoordHash{}(coordinate(p))};}
 double cell_size()const noexcept{return size_;}
private:
 std::int64_t to_cell(double value)const{
  if(!std::isfinite(value))throw std::invalid_argument("world position must be finite");
  const long double cell=std::floor(static_cast<long double>(value)/static_cast<long double>(size_));
  const long double signed_limit=std::ldexp(1.0L,63);
  if(cell < -signed_limit || cell >= signed_limit)
   throw std::out_of_range("world position exceeds cell coordinate range");
  return static_cast<std::int64_t>(cell);
 }
 double size_;
};
struct RegionLease{ServerID owner{};std::uint64_t epoch{0};};
struct RegionLeaseRecord { RegionID region{}; RegionLease lease{}; };
struct RegionAuthorityPage {
 std::vector<RegionLeaseRecord> leases;
 RegionID next_after{};
 bool has_more{false};
 // Monotonic registry revision captured atomically with this page's contents.
 std::uint64_t revision{0};
};
inline constexpr std::size_t kMaxRegionAuthorityPageSize = 1024;

// Backing-store contract for region ownership. A production multi-process implementation
// must make transfer() a linearizable compare-and-swap on (region, owner, epoch), and lease()
// an authoritative read. can_transfer() is advisory preflight only; transfer() is decisive.
// list_leases_after() uses ascending RegionID keyset pagination. Each page is bounded and
// reflects reads at that page's execution time; pages do not imply a cross-page snapshot.
// Every page must include a registry-wide monotonic revision captured atomically with its rows.
// The revision increments on every successful lease mutation and must never wrap; callers can
// reject a multi-page scan if its revision changes. Production stores should implement this as
// an indexed keyset query and document their consistency guarantees.
// IMPORTANT: for remote durable stores, false from a mutation does not prove that no commit
// occurred: the connection may fail after the database commits but before the acknowledgement
// reaches the caller. On an uncertain result, read lease() and reconcile owner/epoch/revision
// before retrying. Never retry a transfer with a different owner based only on a false result.
class IRegionAuthorityStore {
public:
 virtual ~IRegionAuthorityStore() = default;
 virtual bool assign(RegionID region, ServerID owner) = 0;
 virtual bool can_transfer(RegionID region, ServerID expected_owner,
                           std::uint64_t expected_epoch, ServerID next_owner) const = 0;
 virtual bool transfer(RegionID region, ServerID expected_owner,
                       std::uint64_t expected_epoch, ServerID next_owner) = 0;
 virtual std::optional<RegionLease> lease(RegionID region) const = 0;
 // Point-in-time fence check used before bootstrap readiness is published. This does not
 // reserve the revision; serving paths must still perform authoritative lease checks.
 virtual bool is_revision_current(std::uint64_t expected_revision) const = 0;
 virtual std::optional<RegionAuthorityPage> list_leases_after(
     RegionID after_region, std::size_t limit) const = 0;
};

// In-memory single-process implementation for local hosting and deterministic tests.
// It is not a shared or durable authority store across server processes.
class RegionAuthority final : public IRegionAuthorityStore{
public:
 bool assign(RegionID r,ServerID s) override{
  if(!r||!s)return false;
  auto i=leases_.find(r.value);
  if(i!=leases_.end())return i->second.owner==s;
  if(revision_==std::numeric_limits<std::uint64_t>::max())return false;
  leases_.emplace(r.value,RegionLease{s,1});
  ++revision_;
  return true;
 }
 bool can_transfer(RegionID r,ServerID expected,std::uint64_t expected_epoch,ServerID next)const override{
  auto i=leases_.find(r.value);
  return i!=leases_.end()&&i->second.owner==expected&&i->second.epoch==expected_epoch&&
         next&&expected_epoch!=std::numeric_limits<std::uint64_t>::max()&&
         revision_!=std::numeric_limits<std::uint64_t>::max();
 }
 bool transfer(RegionID r,ServerID expected,ServerID next){
  auto i=leases_.find(r.value);
  return i!=leases_.end()&&transfer(r,expected,i->second.epoch,next);
 }
 bool transfer(RegionID r,ServerID expected,std::uint64_t expected_epoch,ServerID next) override{
  if(!can_transfer(r,expected,expected_epoch,next))return false;
  auto&i=leases_.at(r.value);i.owner=next;++i.epoch;++revision_;return true;
 }
 bool is_authority(RegionID r,ServerID s)const{auto i=leases_.find(r.value);return i!=leases_.end()&&i->second.owner==s;}
 std::optional<RegionLease> lease(RegionID r)const override{auto i=leases_.find(r.value);if(i==leases_.end())return{};return i->second;}
 bool is_revision_current(std::uint64_t expected_revision) const override {
  return revision_ == expected_revision;
 }
 std::optional<RegionAuthorityPage> list_leases_after(
     RegionID after_region, std::size_t limit) const override {
  if (limit == 0 || limit > kMaxRegionAuthorityPageSize) return std::nullopt;
  RegionAuthorityPage page;
  auto it = after_region ? leases_.upper_bound(after_region.value) : leases_.begin();
  page.leases.reserve(limit);
  while (it != leases_.end() && page.leases.size() < limit) {
   page.leases.push_back({RegionID{it->first}, it->second});
   page.next_after = RegionID{it->first};
   ++it;
  }
  page.has_more = it != leases_.end();
  page.revision = revision_;
  return page;
 }
private:
 std::map<std::uint64_t,RegionLease>leases_;
 std::uint64_t revision_{0};
};
class SpatialHashGrid{
public:explicit SpatialHashGrid(double s=100):grid_(s){}
 void upsert(EntityID id,Vec3 p){if(!id)throw std::invalid_argument("entity id must be non-zero");auto c=grid_.coordinate(p);remove(id);buckets_[c].push_back(id);locations_[id.value]=c;positions_[id.value]=p;}
 void remove(EntityID id){auto i=locations_.find(id.value);if(i==locations_.end())return;auto b=buckets_.find(i->second);if(b!=buckets_.end()){auto&v=b->second;v.erase(std::remove(v.begin(),v.end(),id),v.end());if(v.empty())buckets_.erase(b);}locations_.erase(i);positions_.erase(id.value);}
 std::vector<EntityID> query(Vec3 p,double radius)const{
  std::vector<EntityID>out;
  if(!std::isfinite(p.x)||!std::isfinite(p.y)||!std::isfinite(p.z)||!std::isfinite(radius)||radius<0)return out;
  const Vec3 min{p.x-radius,p.y-radius,p.z-radius},max{p.x+radius,p.y+radius,p.z+radius};
  if(!std::isfinite(min.x)||!std::isfinite(min.y)||!std::isfinite(min.z)||!std::isfinite(max.x)||!std::isfinite(max.y)||!std::isfinite(max.z))return out;
  CellCoord lo,hi;
  try{lo=grid_.coordinate(min);hi=grid_.coordinate(max);}catch(const std::exception&){return out;}
  const long double nx=static_cast<long double>(hi.x)-lo.x+1,ny=static_cast<long double>(hi.y)-lo.y+1,nz=static_cast<long double>(hi.z)-lo.z+1;
  constexpr long double max_cells=1048576.0L;
  if(nx<=0||ny<=0||nz<=0||nx>max_cells||ny>max_cells||nz>max_cells||nx*ny*nz>max_cells)return out;
  const auto r2=radius*radius;
  for(auto x=lo.x;;){
   for(auto y=lo.y;;){
    for(auto z=lo.z;;){auto i=buckets_.find({x,y,z});if(i!=buckets_.end())for(auto id:i->second){auto q=positions_.find(id.value);if(q!=positions_.end()&&distance_squared(p,q->second)<=r2)out.push_back(id);}if(z==hi.z)break;
     ++z;}
    if(y==hi.y)break;
    ++y;
   }
   if(x==hi.x)break;
   ++x;
  }
  return out;
 }
 std::size_t bucket_count()const noexcept{return buckets_.size();}
private:WorldGrid grid_;std::unordered_map<CellCoord,std::vector<EntityID>,CellCoordHash>buckets_;std::unordered_map<std::uint64_t,CellCoord>locations_;std::unordered_map<std::uint64_t,Vec3>positions_;
};
struct ReplicatedEntity{EntityID id{};EntityType type{EntityType::Unknown};EntityState state{};};
enum class ReplicationKind:std::uint8_t{Snapshot,Delta,Despawn};
struct ReplicationBatch{ReplicationKind kind{ReplicationKind::Snapshot};std::uint64_t sequence{0};std::vector<ReplicatedEntity>entities;std::vector<EntityID>despawns;std::size_t estimated_bytes{0};};
struct ReplicationClientState{Vec3 position{};double view_distance{500};bool initialized{false};std::uint64_t sequence{0},last_committed_sequence{0};std::unordered_map<std::uint64_t,std::uint64_t>revisions;};
class ReplicationManager{
public:
 bool add_client(ClientID id,Vec3 p,double d){if(!id||!valid_position(p)||!std::isfinite(d)||d<0)return false;clients_[id.value]={p,d,false,0,0,{}};return true;}
 bool update_client(ClientID id,Vec3 p,double d){auto i=clients_.find(id.value);if(i==clients_.end()||!valid_position(p)||!std::isfinite(d)||d<0)return false;i->second.position=p;i->second.view_distance=d;return true;}
 bool remove_client(ClientID id){return clients_.erase(id.value)!=0;}
 // Invalidates the client's replication baseline without resetting its monotonic sequence.
 // The next build() is a full snapshot, suitable for application-level resynchronization.
 bool force_snapshot(ClientID id){
  auto i=clients_.find(id.value);if(i==clients_.end())return false;
  i->second.initialized=false;i->second.revisions.clear();return true;
 }
 // build() is non-committing: call commit() only after every encoded chunk has been accepted
 // by the transport's channel queue. If sending is rejected, build() can be retried safely.
 ReplicationBatch build(ClientID id,const EntityRegistry&entities,const SpatialHashGrid&spatial){
  ReplicationBatch b;auto i=clients_.find(id.value);if(i==clients_.end())return b;auto&c=i->second;
  if(c.sequence==std::numeric_limits<std::uint64_t>::max())throw std::overflow_error("replication sequence exhausted");
  b.sequence=++c.sequence;b.kind=c.initialized?ReplicationKind::Delta:ReplicationKind::Snapshot;
  auto visible=spatial.query(c.position,c.view_distance);std::unordered_set<std::uint64_t>now;now.reserve(visible.size());
  for(auto entity_id:visible){auto*e=entities.find(entity_id);if(!e)continue;now.insert(entity_id.value);auto old=c.revisions.find(entity_id.value);
   if(old==c.revisions.end()||old->second!=e->state.revision){b.entities.push_back({entity_id,e->type,e->state});b.estimated_bytes+=sizeof(std::uint64_t)+sizeof(std::uint16_t)+sizeof(EntityState);}
  }
  for(const auto&entry:c.revisions)if(!now.contains(entry.first)){b.despawns.push_back({entry.first});b.estimated_bytes+=sizeof(std::uint64_t);}
  return b;
 }
 // Region-scoped build. Use a dedicated ReplicationManager instance per region so
 // each client's revision baseline and despawn set cannot leak across region boundaries.
 ReplicationBatch build_region(ClientID id,RegionID region,const EntityRegistry&entities,const SpatialHashGrid&spatial){
  ReplicationBatch b;auto i=clients_.find(id.value);if(i==clients_.end()||!region)return b;auto&c=i->second;
  if(c.sequence==std::numeric_limits<std::uint64_t>::max())throw std::overflow_error("replication sequence exhausted");
  b.sequence=++c.sequence;b.kind=c.initialized?ReplicationKind::Delta:ReplicationKind::Snapshot;
  auto visible=spatial.query(c.position,c.view_distance);std::unordered_set<std::uint64_t>now;now.reserve(visible.size());
  for(auto entity_id:visible){auto*e=entities.find(entity_id);if(!e||e->region!=region)continue;now.insert(entity_id.value);auto old=c.revisions.find(entity_id.value);
   if(old==c.revisions.end()||old->second!=e->state.revision){b.entities.push_back({entity_id,e->type,e->state});b.estimated_bytes+=sizeof(std::uint64_t)+sizeof(std::uint16_t)+sizeof(EntityState);}
  }
  for(const auto&entry:c.revisions)if(!now.contains(entry.first)){b.despawns.push_back({entry.first});b.estimated_bytes+=sizeof(std::uint64_t);}
  return b;
 }
 // Commits the exact state represented by a batch. Older/out-of-order completions cannot roll
 // client state backwards. A successful reliable-channel enqueue is the intended commit point.
 bool can_commit(ClientID id,const ReplicationBatch&batch)const{
  auto i=clients_.find(id.value);if(i==clients_.end()||batch.sequence==0||batch.sequence>i->second.sequence||batch.sequence<=i->second.last_committed_sequence)return false;
  for(const auto&e:batch.entities)if(!e.id)return false;
  for(auto entity_id:batch.despawns)if(!entity_id)return false;
  return true;
 }
 // Releases the most recently allocated batch sequence when admission failed
 // before any packet became visible to the client. Only the current tail reservation
 // can be rolled back; earlier outstanding batches may still be committed.
 bool discard_uncommitted(ClientID id,const ReplicationBatch&batch){
  auto i=clients_.find(id.value);
  if(i==clients_.end()||batch.sequence==0||
     batch.sequence!=i->second.sequence||
     batch.sequence<=i->second.last_committed_sequence)return false;
  --i->second.sequence;
  return true;
 }
 bool commit(ClientID id,const ReplicationBatch&batch){
  if(!can_commit(id,batch))return false;
  auto&c=clients_.at(id.value);for(const auto&e:batch.entities)c.revisions[e.id.value]=e.state.revision;
  for(auto entity_id:batch.despawns)c.revisions.erase(entity_id.value);
  c.initialized=true;c.last_committed_sequence=batch.sequence;return true;
 }
 std::size_t client_count()const noexcept{return clients_.size();}
private:
 static bool valid_position(Vec3 p)noexcept{return std::isfinite(p.x)&&std::isfinite(p.y)&&std::isfinite(p.z);}
 std::unordered_map<std::uint64_t,ReplicationClientState>clients_;
};
} // namespace dwe::world
