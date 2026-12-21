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
        const auto failed = handler_failures_;
        return [enqueue, abort, rejected, failed](
                   dwe::core::SessionId session, ServerID peer,
                   std::uint64_t transfer_id, RegionID region,
                   std::uint64_t source_epoch,
                   RegionHandoffInterruptionReason reason) noexcept {
            const RegionHandoffInterruption interruption{
                session, peer, transfer_id, region, source_epoch, reason};
            try {
                if (!enqueue([abort, interruption, failed] {
                        try { abort(interruption); }
                        catch (...) { failed->fetch_add(1, std::memory_order_relaxed); }
                    }))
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
    // Counts work accepted by the queue whose world-thread handler later threw.
    std::size_t handler_failures() const noexcept {
        return handler_failures_->load(std::memory_order_relaxed);
    }

private:
    EnqueueFn enqueue_;
    AbortFn abort_;
    std::shared_ptr<std::atomic<std::size_t>> rejected_enqueues_;
    std::shared_ptr<std::atomic<std::size_t>> handler_failures_{std::make_shared<std::atomic<std::size_t>>(0)};
};


// Immutable control-plane message copied from the dispatcher consumer to the world thread.
struct RegionHandoffControlMessage {
    dwe::core::SessionId session{0};
    ServerID peer{};
    RegionHandoffWireMessage message;
};

// Queues validated ACK/NACK/STATUS/ABORT messages for serialized world-thread handling.
// The handler must interpret protocol codes explicitly; this bridge does not assign
// semantics to host-defined ACK/NACK reasons or STATUS phases.
class RegionHandoffControlMessageWorldThreadBridge {
public:
    using WorkItem = std::function<void()>;
    using EnqueueFn = std::function<bool(WorkItem)>;
    using HandleFn = std::function<void(const RegionHandoffControlMessage&)>;

    RegionHandoffControlMessageWorldThreadBridge(EnqueueFn enqueue, HandleFn handle)
        : enqueue_(std::move(enqueue)), handle_(std::move(handle)),
          rejected_enqueues_(std::make_shared<std::atomic<std::size_t>>(0)) {
        if (!enqueue_ || !handle_)
            throw std::invalid_argument("invalid region handoff control-message bridge");
    }

    RegionHandoffControlPlaneDispatcher::ControlMessageFn callback() const {
        const auto enqueue = enqueue_;
        const auto handle = handle_;
        const auto rejected = rejected_enqueues_;
        const auto failed = handler_failures_;
        return [enqueue, handle, rejected, failed](
                   dwe::core::SessionId session, ServerID peer,
                   const RegionHandoffWireMessage& message) noexcept {
            const RegionHandoffControlMessage event{session, peer, message};
            try {
                if (enqueue([handle, event, failed] {
                        try { handle(event); }
                        catch (...) { failed->fetch_add(1, std::memory_order_relaxed); }
                    })) return true;
            } catch (...) {
                // Queue admission failures are reported without escaping into dispatcher.
            }
            rejected->fetch_add(1, std::memory_order_relaxed);
            return false;
        };
    }

    std::size_t rejected_enqueues() const noexcept {
        return rejected_enqueues_->load(std::memory_order_relaxed);
    }
    // Counts queued work whose handler threw after admission. Such work is not auto-retried.
    std::size_t handler_failures() const noexcept {
        return handler_failures_->load(std::memory_order_relaxed);
    }

private:
    EnqueueFn enqueue_;
    HandleFn handle_;
    std::shared_ptr<std::atomic<std::size_t>> rejected_enqueues_;
    std::shared_ptr<std::atomic<std::size_t>> handler_failures_{std::make_shared<std::atomic<std::size_t>>(0)};
};

} // namespace dwe::world
