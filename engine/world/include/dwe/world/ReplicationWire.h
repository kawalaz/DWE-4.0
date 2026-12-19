#pragma once
#include "dwe/core/Packet.h"
#include "dwe/world/WorldReplication.h"
#include "dwe/world/ReplicationLoadMetrics.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>
namespace dwe::world {
inline constexpr std::uint32_t kReplicationWireMagic=0x44575250;
inline constexpr std::uint8_t kReplicationWireVersion=2;
inline constexpr std::size_t kReplicationWireHeaderSize=22;
enum class ReplicationPriority:std::uint8_t{Critical,High,Normal,Low};
namespace replication_wire_detail {
inline void u16(std::vector<std::uint8_t>&o,std::uint16_t v){o.push_back(v>>8);o.push_back(v);}
inline void u32(std::vector<std::uint8_t>&o,std::uint32_t v){for(int s=24;s>=0;s-=8)o.push_back(v>>s);}
inline void u64(std::vector<std::uint8_t>&o,std::uint64_t v){for(int s=56;s>=0;s-=8)o.push_back(std::uint8_t(v>>s));}
inline void var(std::vector<std::uint8_t>&o,std::uint64_t v){while(v>=128){o.push_back(std::uint8_t(v)|128);v>>=7;}o.push_back(std::uint8_t(v));}
inline std::uint64_t zz(std::int64_t v){return v>=0?std::uint64_t(v)*2:std::uint64_t(-(v+1))*2+1;}
inline std::int64_t unzz(std::uint64_t v){return std::int64_t(v>>1)^-std::int64_t(v&1);}
inline bool readvar(std::span<const std::uint8_t>d,std::size_t&p,std::uint64_t&v){v=0;for(unsigned s=0;s<64;s+=7){if(p>=d.size())return false;auto b=d[p++];if(s==63&&(b&0xfe))return false;v|=std::uint64_t(b&127)<<s;if(!(b&128))return true;}return false;}
inline bool read16(std::span<const std::uint8_t>d,std::size_t&p,std::uint16_t&v){if(p+2>d.size())return false;v=(std::uint16_t(d[p])<<8)|d[p+1];p+=2;return true;}
inline bool read32(std::span<const std::uint8_t>d,std::size_t&p,std::uint32_t&v){if(p+4>d.size())return false;v=0;for(int i=0;i<4;++i)v=(v<<8)|d[p++];return true;}
inline bool read64(std::span<const std::uint8_t>d,std::size_t&p,std::uint64_t&v){if(p+8>d.size())return false;v=0;for(int i=0;i<8;++i)v=(v<<8)|d[p++];return true;}
inline bool quant(double v,double scale,std::int64_t lo,std::int64_t hi,std::int64_t&out){if(!std::isfinite(v)||v<double(lo)/scale||v>double(hi)/scale)return false;out=std::llround(v*scale);return true;}
inline std::vector<std::uint8_t> entity(const ReplicatedEntity&e){std::vector<std::uint8_t>r;std::int64_t q[6];if(!quant(e.state.position.x,1000,-2147483648LL,2147483647LL,q[0])||!quant(e.state.position.y,1000,-2147483648LL,2147483647LL,q[1])||!quant(e.state.position.z,1000,-2147483648LL,2147483647LL,q[2])||!quant(e.state.velocity.x,100,-32768,32767,q[3])||!quant(e.state.velocity.y,100,-32768,32767,q[4])||!quant(e.state.velocity.z,100,-32768,32767,q[5]))throw std::out_of_range("transform outside replication quantization range");r.push_back(0);var(r,e.id.value);var(r,std::uint16_t(e.type));r.push_back(std::uint8_t(e.state.lifecycle));var(r,e.state.revision);for(auto v:q)var(r,zz(v));return r;}
inline std::vector<std::uint8_t> despawn(EntityID id){std::vector<std::uint8_t>r{1};var(r,id.value);return r;}
}
class BinaryReplicationCodec {
public:
 static std::vector<std::vector<std::uint8_t>> encode(const ReplicationBatch&b,std::size_t limit=dwe::core::kMaxChannelDataSize){
  if(limit<=kReplicationWireHeaderSize||limit>dwe::core::kMaxChannelDataSize)throw std::invalid_argument("invalid DWEP payload limit");
  std::vector<std::vector<std::uint8_t>> records;for(auto&e:b.entities)records.push_back(replication_wire_detail::entity(e));for(auto id:b.despawns)records.push_back(replication_wire_detail::despawn(id));
  std::vector<std::vector<std::uint8_t>> chunks(1);std::size_t used=kReplicationWireHeaderSize;for(auto&r:records){if(r.size()+kReplicationWireHeaderSize>limit)throw std::length_error("replication record too large");if(used+r.size()>limit){chunks.emplace_back();used=kReplicationWireHeaderSize;}chunks.back().insert(chunks.back().end(),r.begin(),r.end());used+=r.size();}
  if(chunks.size()>65535)throw std::length_error("too many chunks");std::vector<std::vector<std::uint8_t>>out;
  for(std::size_t i=0;i<chunks.size();++i){std::size_t p=0;std::uint16_t n=0;while(p<chunks[i].size()){auto kind=chunks[i][p++];std::uint64_t v;if(!replication_wire_detail::readvar(chunks[i],p,v))throw std::logic_error("record encoding");if(kind==0){if(!replication_wire_detail::readvar(chunks[i],p,v)||p>=chunks[i].size())throw std::logic_error("record encoding");++p;for(int k=0;k<7;++k)if(!replication_wire_detail::readvar(chunks[i],p,v))throw std::logic_error("record encoding");}++n;}
   std::vector<std::uint8_t>d;replication_wire_detail::u32(d,kReplicationWireMagic);d.push_back(kReplicationWireVersion);d.push_back(std::uint8_t(b.kind));replication_wire_detail::u64(d,b.sequence);replication_wire_detail::u16(d,std::uint16_t(i));replication_wire_detail::u16(d,std::uint16_t(chunks.size()));replication_wire_detail::u16(d,n);replication_wire_detail::u16(d,0);d.insert(d.end(),chunks[i].begin(),chunks[i].end());if(d.size()>limit)throw std::logic_error("chunk overflow");out.push_back(std::move(d));}
  return out;
 }
 static bool decode(std::span<const std::uint8_t>d,ReplicationBatch&out,std::uint16_t*index=nullptr,std::uint16_t*total=nullptr){
  if(d.size()<kReplicationWireHeaderSize||d.size()>dwe::core::kMaxChannelDataSize)return false;std::size_t p=0;std::uint32_t magic;std::uint64_t seq;std::uint16_t ix,all,count,reserved;if(!replication_wire_detail::read32(d,p,magic)||magic!=kReplicationWireMagic||d[p++]!=kReplicationWireVersion)return false;auto kind=d[p++];if(kind>2||!replication_wire_detail::read64(d,p,seq)||!replication_wire_detail::read16(d,p,ix)||!replication_wire_detail::read16(d,p,all)||!replication_wire_detail::read16(d,p,count)||!replication_wire_detail::read16(d,p,reserved)||!all||ix>=all||reserved)return false;
  ReplicationBatch tmp;tmp.kind=ReplicationKind(kind);tmp.sequence=seq;
  for(unsigned n=0;n<count;++n){if(p>=d.size())return false;auto tag=d[p++];std::uint64_t id;if(!replication_wire_detail::readvar(d,p,id)||!id)return false;if(tag==1){tmp.despawns.push_back({id});continue;}if(tag!=0)return false;std::uint64_t type,rev,q[6];if(!replication_wire_detail::readvar(d,p,type)||type>std::uint16_t(EntityType::Vehicle)||p>=d.size())return false;auto life=d[p++];if(life>std::uint8_t(EntityLifecycle::Destroyed)||!replication_wire_detail::readvar(d,p,rev))return false;for(auto&v:q)if(!replication_wire_detail::readvar(d,p,v))return false;ReplicatedEntity e;e.id={id};e.type=EntityType(type);e.state.revision=rev;e.state.lifecycle=EntityLifecycle(life);e.state.position={double(replication_wire_detail::unzz(q[0]))/1000,double(replication_wire_detail::unzz(q[1]))/1000,double(replication_wire_detail::unzz(q[2]))/1000};e.state.velocity={double(replication_wire_detail::unzz(q[3]))/100,double(replication_wire_detail::unzz(q[4]))/100,double(replication_wire_detail::unzz(q[5]))/100};tmp.entities.push_back(e);}
  if(p!=d.size())return false;tmp.estimated_bytes=d.size();out=std::move(tmp);if(index)*index=ix;if(total)*total=all;return true;
 }
};

class ReplicationChunkAssembler {
 struct Pending {
  ReplicationKind kind{ReplicationKind::Snapshot};
  std::uint64_t sequence{0};
  std::vector<std::optional<ReplicationBatch>> chunks;
  std::vector<std::optional<std::vector<std::uint8_t>>> wire_chunks;
  std::size_t bytes{0};
  std::chrono::steady_clock::time_point created{};
 };
 std::unordered_map<std::uint64_t,Pending> pending_;
 std::size_t max_pending_{8},max_bytes_{2u<<20},pending_bytes_{0};
 std::chrono::milliseconds timeout_{1000};
public:
 explicit ReplicationChunkAssembler(std::size_t max_pending=8,std::size_t max_bytes=2u<<20,
   std::chrono::milliseconds timeout=std::chrono::milliseconds(1000))
  :max_pending_(std::max<std::size_t>(1,max_pending)),max_bytes_(std::max<std::size_t>(dwe::core::kMaxChannelDataSize,max_bytes)),timeout_(timeout){}
 void expire(std::chrono::steady_clock::time_point now=std::chrono::steady_clock::now()){
  for(auto i=pending_.begin();i!=pending_.end();){if(now-i->second.created>=timeout_){pending_bytes_-=i->second.bytes;i=pending_.erase(i);}else ++i;}
 }
 // Returns a complete batch only after every chunk has arrived. Invalid, inconsistent,
 // duplicate-conflicting, oversized, or timed-out input is rejected without partial delivery.
 std::optional<ReplicationBatch> accept(std::span<const std::uint8_t> wire,
   std::chrono::steady_clock::time_point now=std::chrono::steady_clock::now()){
  expire(now);ReplicationBatch part;std::uint16_t index=0,total=0;
  if(!BinaryReplicationCodec::decode(wire,part,&index,&total))return std::nullopt;
  auto it=pending_.find(part.sequence);
  if(it==pending_.end()){
   if(total>max_bytes_/kReplicationWireHeaderSize||pending_.size()>=max_pending_||wire.size()>max_bytes_-pending_bytes_)return std::nullopt;
   Pending p;p.kind=part.kind;p.sequence=part.sequence;p.chunks.resize(total);p.wire_chunks.resize(total);p.created=now;
   it=pending_.emplace(part.sequence,std::move(p)).first;
  }
  auto& p=it->second;
  if(p.kind!=part.kind||p.chunks.size()!=total){pending_bytes_-=p.bytes;pending_.erase(it);return std::nullopt;}
  if(p.chunks[index]){
   const bool identical=p.wire_chunks[index]&&p.wire_chunks[index]->size()==wire.size()&&std::equal(p.wire_chunks[index]->begin(),p.wire_chunks[index]->end(),wire.begin());
   if(identical)return std::nullopt;
   pending_bytes_-=p.bytes;pending_.erase(it);return std::nullopt;
  }
  if(wire.size()>max_bytes_-pending_bytes_){pending_bytes_-=p.bytes;pending_.erase(it);return std::nullopt;}
  p.bytes+=wire.size();pending_bytes_+=wire.size();p.wire_chunks[index]=std::vector<std::uint8_t>(wire.begin(),wire.end());p.chunks[index]=std::move(part);
  for(const auto& c:p.chunks)if(!c)return std::nullopt;
  ReplicationBatch result;result.kind=p.kind;result.sequence=p.sequence;
  for(auto& c:p.chunks){result.entities.insert(result.entities.end(),c->entities.begin(),c->entities.end());result.despawns.insert(result.despawns.end(),c->despawns.begin(),c->despawns.end());result.estimated_bytes+=c->estimated_bytes;}
  pending_bytes_-=p.bytes;pending_.erase(it);return result;
 }
 std::size_t pending_batches()const noexcept{return pending_.size();}
 std::size_t pending_bytes()const noexcept{return pending_bytes_;}
};

class ReplicationOutbox {
 struct Client{std::array<std::deque<std::vector<std::uint8_t>>,4>q;double rate{0},burst{0},tokens{0};std::size_t queued_bytes{0},max_queued_bytes{4u<<20};std::size_t schedule_cursor{0};std::chrono::steady_clock::time_point last{};ReplicationLoadMetrics* metrics{nullptr};std::uint64_t metrics_client_id{0};bool reject_low_priority_when_slow{false};};
 std::unordered_map<std::uint64_t,Client>clients_;
 std::uint64_t dispatch_cursor_client_{0};
 static constexpr std::array<std::size_t,15> schedule_{{0,0,0,0,0,0,0,0,1,1,1,1,2,2,3}};
 static bool valid_packet(const std::vector<std::uint8_t>&d){return !d.empty()&&d.size()<=dwe::core::kMaxChannelDataSize;}
 static void refill(Client&c,std::chrono::steady_clock::time_point now){auto dt=std::chrono::duration<double>(now-c.last).count();if(dt>0){c.tokens=std::min(c.burst,c.tokens+dt*c.rate);c.last=now;}}
 template<class Send> std::size_t dispatch_impl(Client&c,Send&&send,std::chrono::steady_clock::time_point now,std::size_t max_packets){
  refill(c,now);std::size_t sent=0;
  while(sent<max_packets){
   bool selected=false;
   for(std::size_t scan=0;scan<schedule_.size();++scan){
    const auto slot=(c.schedule_cursor+scan)%schedule_.size();const auto priority=schedule_[slot];auto&q=c.q[priority];
    if(q.empty()||c.tokens<double(q.front().size()))continue;
    if(!send(std::span<const std::uint8_t>(q.front().data(),q.front().size()))){if(c.metrics)c.metrics->record_retry(c.metrics_client_id);return sent;}
    const auto bytes=q.front().size();c.tokens-=double(bytes);c.queued_bytes-=bytes;q.pop_front();if(c.metrics)c.metrics->record_dequeued(c.metrics_client_id,bytes);c.schedule_cursor=(slot+1)%schedule_.size();++sent;selected=true;break;
   }
   if(!selected)break;
  }
  return sent;
 }
public:
 bool configure(ClientID id,double bytes_per_second,double burst,std::size_t max_queued_bytes=4u<<20,ReplicationLoadMetrics* metrics=nullptr){if(!id||!std::isfinite(bytes_per_second)||!std::isfinite(burst)||bytes_per_second<0||burst<dwe::core::kMaxChannelDataSize||max_queued_bytes<dwe::core::kMaxChannelDataSize)return false;auto&c=clients_[id.value];c.rate=bytes_per_second;c.burst=burst;c.tokens=burst;c.max_queued_bytes=max_queued_bytes;c.last=std::chrono::steady_clock::now();c.metrics=metrics;c.metrics_client_id=id.value;if(metrics)metrics->add_client(id.value);return true;}
 bool enqueue(ClientID id,ReplicationPriority p,std::vector<std::uint8_t>d){std::vector<std::vector<std::uint8_t>>batch;batch.push_back(std::move(d));return enqueue_batch(id,p,std::move(batch));}
 // All chunks are admitted or none are. This prevents a bounded queue from retaining only
 // the first part of a logical replication batch.
 bool enqueue_batch(ClientID id,ReplicationPriority p,std::vector<std::vector<std::uint8_t>>batch){
  auto i=clients_.find(id.value);if(i==clients_.end()||std::size_t(p)>=4)return false;auto&c=i->second;
  if(c.reject_low_priority_when_slow&&c.metrics&&c.metrics->is_slow(c.metrics_client_id)&&p>=ReplicationPriority::Normal)return false;
  std::size_t bytes=0;std::vector<std::size_t> packet_sizes;packet_sizes.reserve(batch.size());for(const auto&d:batch){if(!valid_packet(d)||bytes>c.max_queued_bytes-d.size())return false;bytes+=d.size();packet_sizes.push_back(d.size());}
  if(c.queued_bytes>c.max_queued_bytes||bytes>c.max_queued_bytes-c.queued_bytes)return false;
  auto&q=c.q[std::size_t(p)];const auto old_size=q.size();
  try{for(auto&d:batch)q.push_back(std::move(d));}catch(...){while(q.size()>old_size)q.pop_back();return false;}
  c.queued_bytes+=bytes;if(c.metrics)for(const auto packet_bytes:packet_sizes)c.metrics->record_enqueued(c.metrics_client_id,packet_bytes);return true;
 }
 std::vector<std::vector<std::uint8_t>> drain(ClientID id,std::chrono::steady_clock::time_point now=std::chrono::steady_clock::now(),std::size_t max_packets=64){
  std::vector<std::vector<std::uint8_t>>out;auto i=clients_.find(id.value);if(i==clients_.end())return out;auto&c=i->second;
  dispatch_impl(c,[&](std::span<const std::uint8_t>p){out.emplace_back(p.begin(),p.end());return true;},now,max_packets);return out;
 }
 // Dispatch leaves the front packet queued and does not spend tokens when the transport rejects it.
 template<class Send> std::size_t dispatch(ClientID id,Send&&send,std::chrono::steady_clock::time_point now=std::chrono::steady_clock::now(),std::size_t max_packets=64){
  auto i=clients_.find(id.value);if(i==clients_.end())return 0;return dispatch_impl(i->second,std::forward<Send>(send),now,max_packets);
 }
 // Dispatches clients in stable round-robin order. A transport rejection stops only
 // that client's current turn; the scheduler continues with the remaining clients.
 template<class Send> std::size_t dispatch_all(Send&&send,
   std::chrono::steady_clock::time_point now=std::chrono::steady_clock::now(),
   std::size_t max_packets_per_client=8,std::size_t max_total_packets=256){
  if(clients_.empty()||!max_packets_per_client||!max_total_packets)return 0;
  std::vector<std::uint64_t> ids;ids.reserve(clients_.size());
  for(const auto&entry:clients_)ids.push_back(entry.first);
  std::sort(ids.begin(),ids.end());
  auto start=std::upper_bound(ids.begin(),ids.end(),dispatch_cursor_client_);
  std::size_t index=start==ids.end()?0:std::size_t(start-ids.begin());
  std::size_t sent=0;
  for(std::size_t visited=0;visited<ids.size()&&sent<max_total_packets;++visited){
   const auto id=ids[(index+visited)%ids.size()];
   dispatch_cursor_client_=id;
   auto found=clients_.find(id);
   if(found==clients_.end())continue;
   const auto budget=std::min(max_packets_per_client,max_total_packets-sent);
   sent+=dispatch_impl(found->second,[&](std::span<const std::uint8_t>packet){
    return send(ClientID{id},packet);
   },now,budget);
  }
  return sent;
 }
 bool set_slow_client_backpressure(ClientID id,bool enabled=true){auto i=clients_.find(id.value);if(i==clients_.end())return false;i->second.reject_low_priority_when_slow=enabled;return true;}
 bool remove_client(ClientID id){auto i=clients_.find(id.value);if(i==clients_.end())return false;if(i->second.metrics)i->second.metrics->remove_client(id.value);clients_.erase(i);return true;}
 std::size_t queued(ClientID id)const{auto i=clients_.find(id.value);if(i==clients_.end())return 0;std::size_t n=0;for(auto&q:i->second.q)n+=q.size();return n;}
 std::size_t queued_bytes(ClientID id)const{auto i=clients_.find(id.value);return i==clients_.end()?0:i->second.queued_bytes;}
};
enum class MigrationPhase:std::uint8_t{Idle,Prepared,Frozen,Committed,Activated,Aborted};
struct RegionMigration{RegionID region{};ServerID source{},target{};std::uint64_t old_epoch{0},new_epoch{0};MigrationPhase phase{MigrationPhase::Idle};};
class RegionMigrationCoordinator {
 RegionAuthority&authority_;std::unordered_map<std::uint64_t,RegionMigration>m_;
public:
 explicit RegionMigrationCoordinator(RegionAuthority&a):authority_(a){}
 bool prepare(RegionID r,ServerID from,ServerID to){auto l=authority_.lease(r);if(!l||l->owner!=from||!to||to==from)return false;auto i=m_.find(r.value);if(i!=m_.end()&&i->second.phase!=MigrationPhase::Activated&&i->second.phase!=MigrationPhase::Aborted)return false;m_[r.value]={r,from,to,l->epoch,0,MigrationPhase::Prepared};return true;}
 bool freeze(RegionID r,ServerID from,std::uint64_t epoch){auto i=m_.find(r.value);if(i==m_.end()||i->second.phase!=MigrationPhase::Prepared||i->second.source!=from||i->second.old_epoch!=epoch||!authority_.is_authority(r,from))return false;i->second.phase=MigrationPhase::Frozen;return true;}
 bool commit(RegionID r){auto i=m_.find(r.value);if(i==m_.end()||i->second.phase!=MigrationPhase::Frozen||!authority_.transfer(r,i->second.source,i->second.target))return false;i->second.new_epoch=authority_.lease(r)->epoch;i->second.phase=MigrationPhase::Committed;return true;}
 bool activate(RegionID r,ServerID to,std::uint64_t epoch){auto i=m_.find(r.value);if(i==m_.end()||i->second.phase!=MigrationPhase::Committed||i->second.target!=to||i->second.new_epoch!=epoch||!authority_.is_authority(r,to))return false;i->second.phase=MigrationPhase::Activated;return true;}
 bool abort(RegionID r){auto i=m_.find(r.value);if(i==m_.end()||i->second.phase==MigrationPhase::Committed||i->second.phase==MigrationPhase::Activated)return false;i->second.phase=MigrationPhase::Aborted;return true;}
 std::optional<RegionMigration>state(RegionID r)const{auto i=m_.find(r.value);return i==m_.end()?std::nullopt:std::optional<RegionMigration>(i->second);}
};
} // namespace dwe::world
