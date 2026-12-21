#pragma once
#include "dwe/world/RegionHandoffCoordinator.h"
#include "dwe/world/RegionHandoffWorldThreadBridge.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <utility>
namespace dwe::world {
enum class RegionHandoffInterruptionHandleResult : std::uint8_t {
    Aborted, RetryPending, AlreadyFinalized, IdentityMismatch, UnknownTransfer, NotAbortable
};
// Identifies which endpoint of the handoff the authenticated remote peer represents.
enum class RegionHandoffRemoteRole : std::uint8_t { Source, Target };
// World-thread-owned registry. Every method runs on the serialized world thread.
// The host must unregister a coordinator before destroying it; entries hold non-owning pointers.
class RegionHandoffWorldThreadRegistry {
public:
    using SourceFn = RegionHandoffCoordinator::SourceFn;
    using Key = std::pair<dwe::core::SessionId, std::uint64_t>;
    bool register_transfer(dwe::core::SessionId session, ServerID peer,
                           std::uint64_t transfer_id, RegionHandoffCoordinator& coordinator,
                           SourceFn unfreeze_source,
                           RegionHandoffRemoteRole remote_role = RegionHandoffRemoteRole::Source) {
        const auto expected_peer = remote_role == RegionHandoffRemoteRole::Source
            ? coordinator.source() : coordinator.target();
        if (session == 0 || !peer || transfer_id == 0 || !unfreeze_source ||
            coordinator.phase() == RegionHandoffPhase::Idle ||
            coordinator.phase() == RegionHandoffPhase::Aborted ||
            peer != expected_peer || !coordinator.region() ||
            coordinator.source_epoch() == 0) return false;
        return entries_.emplace(Key{session, transfer_id},
            Entry{peer, coordinator.region(), coordinator.source_epoch(),
                  &coordinator, std::move(unfreeze_source)}).second;
    }
    RegionHandoffInterruptionHandleResult handle(const RegionHandoffInterruption& interruption) {
        const Key key{interruption.session, interruption.transfer_id};
        const auto it = entries_.find(key);
        if (it == entries_.end()) return RegionHandoffInterruptionHandleResult::UnknownTransfer;
        Entry& entry = it->second;
        if (entry.peer != interruption.peer || entry.region != interruption.region ||
            entry.source_epoch != interruption.source_epoch)
            return RegionHandoffInterruptionHandleResult::IdentityMismatch;
        const auto phase = entry.coordinator->phase();
        if (phase == RegionHandoffPhase::AuthorityCommitted ||
            phase == RegionHandoffPhase::Activated || phase == RegionHandoffPhase::Aborted) {
            entries_.erase(it);
            return RegionHandoffInterruptionHandleResult::AlreadyFinalized;
        }
        if (entry.coordinator->abort(entry.unfreeze_source)) {
            entries_.erase(it);
            return RegionHandoffInterruptionHandleResult::Aborted;
        }
        if (entry.coordinator->phase() == RegionHandoffPhase::AbortPendingRelease)
            return RegionHandoffInterruptionHandleResult::RetryPending;
        entries_.erase(it);
        return RegionHandoffInterruptionHandleResult::NotAbortable;
    }
    // Call before a coordinator is destroyed to prevent dangling non-owning entries.
    std::size_t unregister_coordinator(const RegionHandoffCoordinator& coordinator) noexcept {
        std::size_t removed = 0;
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->second.coordinator == &coordinator) {
                it = entries_.erase(it);
                ++removed;
            } else ++it;
        }
        return removed;
    }
    std::size_t retry_pending_aborts() {
        std::size_t completed = 0;
        for (auto it = entries_.begin(); it != entries_.end();) {
            auto& entry = it->second;
            if (entry.coordinator->phase() != RegionHandoffPhase::AbortPendingRelease) {
                ++it; continue;
            }
            if (entry.coordinator->abort(entry.unfreeze_source)) {
                it = entries_.erase(it); ++completed;
            } else ++it;
        }
        return completed;
    }
    std::size_t size() const noexcept { return entries_.size(); }
private:
    struct Entry {
        ServerID peer{};
        RegionID region{};
        std::uint64_t source_epoch{0};
        RegionHandoffCoordinator* coordinator{nullptr};
        SourceFn unfreeze_source;
    };
    std::map<Key, Entry> entries_;
};
} // namespace dwe::world
