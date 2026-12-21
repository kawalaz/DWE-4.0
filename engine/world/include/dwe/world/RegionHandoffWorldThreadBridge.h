#pragma once

#include "dwe/world/RegionHandoffControlPlaneDispatcher.h"

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>

namespace dwe::world {

// Immutable identity copied from the control-plane consumer to the world thread.
struct RegionHandoffInterruption {
    dwe::core::SessionId session{0};
    ServerID peer{};
    std::uint64_t transfer_id{0};
    RegionID region{};
    std::uint64_t source_epoch{0};
    RegionHandoffInterruptionReason reason{RegionHandoffInterruptionReason::PeerUnavailable};
};

// Adapts the dispatcher's interruption callback to a host-owned world-thread queue.
// EnqueueFn must be thread-safe and asynchronous: it must never execute work inline.
// AbortFn runs only when the host drains that queue on its serialized world thread.
// The host remains responsible for resolving (session, transfer_id), validating the
// remaining identity fields, and calling RegionHandoffCoordinator::abort().
class RegionHandoffWorldThreadBridge {
public:
    using WorkItem = std::function<void()>;
    using EnqueueFn = std::function<bool(WorkItem)>;
    using AbortFn = std::function<void(const RegionHandoffInterruption&)>;

    RegionHandoffWorldThreadBridge(EnqueueFn enqueue, AbortFn abort)
        : enqueue_(std::move(enqueue)), abort_(std::move(abort)),
          rejected_enqueues_(std::make_shared<std::atomic<std::size_t>>(0)) {
        if (!enqueue_ || !abort_)
            throw std::invalid_argument("invalid region handoff world-thread bridge");
    }

    RegionHandoffControlPlaneDispatcher::TransferInterruptedFn callback() const {
        const auto enqueue = enqueue_;
        const auto abort = abort_;
        const auto rejected = rejected_enqueues_;
        return [enqueue, abort, rejected](
                   dwe::core::SessionId session, ServerID peer,
                   std::uint64_t transfer_id, RegionID region,
                   std::uint64_t source_epoch,
                   RegionHandoffInterruptionReason reason) noexcept {
            const RegionHandoffInterruption interruption{
                session, peer, transfer_id, region, source_epoch, reason};
            try {
                if (!enqueue([abort, interruption] { abort(interruption); }))
                    rejected->fetch_add(1, std::memory_order_relaxed);
            } catch (...) {
                // Do not let a queue-admission exception interrupt dispatcher cleanup.
                rejected->fetch_add(1, std::memory_order_relaxed);
            }
        };
    }

    std::size_t rejected_enqueues() const noexcept {
        return rejected_enqueues_->load(std::memory_order_relaxed);
    }

private:
    EnqueueFn enqueue_;
    AbortFn abort_;
    std::shared_ptr<std::atomic<std::size_t>> rejected_enqueues_;
};

} // namespace dwe::world
