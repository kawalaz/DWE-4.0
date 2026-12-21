#pragma once
#include "dwe/world/RegionHandoffCoordinator.h"
#include "dwe/world/RegionHandoffWorldThreadBridge.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <stdexcept>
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
    bool unregister_transfer(dwe::core::SessionId session, std::uint64_t transfer_id) noexcept {
        return entries_.erase(Key{session, transfer_id}) != 0;
    }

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

enum class RegionHandoffControlRouteResult : std::uint8_t {
    Dispatched, UnknownTransfer, IdentityMismatch, Replay, InvalidPayload, HandlerMissing, Rejected
};

// World-thread-owned router. It binds a queued control message to the exact registered
// coordinator and authenticated endpoint role before invoking host-defined semantics.
// Numeric protocol reason/phase codes remain opaque and are never mapped to phases here.
class RegionHandoffControlMessageRegistry {
public:
    using Key = std::pair<dwe::core::SessionId, std::uint64_t>;
    using SequenceReasonFn = std::function<bool(
        RegionHandoffCoordinator&, RegionHandoffRemoteRole,
        const RegionHandoffControlMessage&, const RegionHandoffSequenceReason&)>;
    using StatusFn = std::function<bool(
        RegionHandoffCoordinator&, RegionHandoffRemoteRole,
        const RegionHandoffControlMessage&, const RegionHandoffStatusPayload&)>;
    using AbortFn = std::function<bool(
        RegionHandoffCoordinator&, RegionHandoffRemoteRole,
        const RegionHandoffControlMessage&, const RegionHandoffAbortPayload&)>;

    struct Handlers {
        SequenceReasonFn ack;
        SequenceReasonFn nack;
        StatusFn status;
        AbortFn abort;
    };

    explicit RegionHandoffControlMessageRegistry(ServerID local_server,
                                                  std::size_t max_entries = 4096)
        : local_server_(local_server), max_entries_(max_entries) {
        if (!local_server_ || max_entries_ == 0)
            throw std::invalid_argument("invalid local handoff control registry configuration");
    }

    bool register_transfer(dwe::core::SessionId session, ServerID peer,
                           std::uint64_t transfer_id, RegionHandoffCoordinator& coordinator,
                           RegionHandoffRemoteRole remote_role) {
        const auto expected_peer = remote_role == RegionHandoffRemoteRole::Source
            ? coordinator.source() : coordinator.target();
        const auto expected_local = remote_role == RegionHandoffRemoteRole::Source
            ? coordinator.target() : coordinator.source();
        if (session == 0 || !peer || transfer_id == 0 ||
            coordinator.phase() == RegionHandoffPhase::Idle ||
            coordinator.phase() == RegionHandoffPhase::Aborted ||
            peer != expected_peer || local_server_ != expected_local ||
            !coordinator.region() || coordinator.source_epoch() == 0)
            return false;
        const Key key{session, transfer_id};
        if (entries_.contains(key) || entries_.size() >= max_entries_) return false;
        return entries_.emplace(key,
            Entry{peer, remote_role, coordinator.region(), coordinator.source_epoch(),
                  &coordinator, 0}).second;
    }

    RegionHandoffControlRouteResult dispatch(
        const RegionHandoffControlMessage& event, const Handlers& handlers) {
        const auto& message = event.message;
        const auto it = entries_.find(Key{event.session, message.transfer_id});
        if (it == entries_.end()) return RegionHandoffControlRouteResult::UnknownTransfer;
        auto& entry = it->second;
        if (event.peer != entry.peer || message.sender != entry.peer ||
            message.target != local_server_ || message.region != entry.region ||
            message.source_epoch != entry.source_epoch)
            return RegionHandoffControlRouteResult::IdentityMismatch;
        if (message.message_sequence == 0 || message.message_sequence <= entry.last_message_sequence)
            return RegionHandoffControlRouteResult::Replay;
        if (entry.coordinator->phase() == RegionHandoffPhase::Idle ||
            entry.coordinator->phase() == RegionHandoffPhase::Aborted ||
            entry.coordinator->region() != entry.region ||
            entry.coordinator->source_epoch() != entry.source_epoch)
            return RegionHandoffControlRouteResult::IdentityMismatch;

        switch (message.kind) {
        case RegionHandoffMessageKind::Ack:
        case RegionHandoffMessageKind::Nack: {
            const auto payload = RegionHandoffControlPayloadCodec::decode_sequence_reason(
                message.payload);
            if (!payload) return RegionHandoffControlRouteResult::InvalidPayload;
            const auto& handler = message.kind == RegionHandoffMessageKind::Ack
                ? handlers.ack : handlers.nack;
            if (!handler) return RegionHandoffControlRouteResult::HandlerMissing;
            if (!handler(*entry.coordinator, entry.remote_role, event, *payload))
                return RegionHandoffControlRouteResult::Rejected;
            entry.last_message_sequence = message.message_sequence;
            return RegionHandoffControlRouteResult::Dispatched;
        }
        case RegionHandoffMessageKind::Status: {
            const auto payload = RegionHandoffControlPayloadCodec::decode_status(message.payload);
            if (!payload) return RegionHandoffControlRouteResult::InvalidPayload;
            if (!handlers.status) return RegionHandoffControlRouteResult::HandlerMissing;
            if (!handlers.status(*entry.coordinator, entry.remote_role, event, *payload))
                return RegionHandoffControlRouteResult::Rejected;
            entry.last_message_sequence = message.message_sequence;
            return RegionHandoffControlRouteResult::Dispatched;
        }
        case RegionHandoffMessageKind::Abort: {
            const auto payload = RegionHandoffControlPayloadCodec::decode_abort(message.payload);
            if (!payload) return RegionHandoffControlRouteResult::InvalidPayload;
            if (!handlers.abort) return RegionHandoffControlRouteResult::HandlerMissing;
            // Deliberately host-defined: source/target role determines the safe
            // coordinator action; this router never blindly invokes coordinator.abort().
            if (!handlers.abort(*entry.coordinator, entry.remote_role, event, *payload))
                return RegionHandoffControlRouteResult::Rejected;
            entry.last_message_sequence = message.message_sequence;
            return RegionHandoffControlRouteResult::Dispatched;
        }
        default:
            return RegionHandoffControlRouteResult::InvalidPayload;
        }
    }

    // Release one completed/aborted transfer without removing sibling registrations.
    bool unregister_transfer(dwe::core::SessionId session, std::uint64_t transfer_id) noexcept {
        return entries_.erase(Key{session, transfer_id}) != 0;
    }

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

    std::size_t size() const noexcept { return entries_.size(); }

private:
    struct Entry {
        ServerID peer{};
        RegionHandoffRemoteRole remote_role{RegionHandoffRemoteRole::Source};
        RegionID region{};
        std::uint64_t source_epoch{0};
        RegionHandoffCoordinator* coordinator{nullptr};
        std::uint64_t last_message_sequence{0};
    };
    ServerID local_server_{};
    std::size_t max_entries_{4096};
    std::map<Key, Entry> entries_;
};

} // namespace dwe::world
