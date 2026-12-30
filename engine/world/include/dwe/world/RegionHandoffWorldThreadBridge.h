#pragma once

#include "dwe/world/RegionHandoffControlPlaneDispatcher.h"

#include <atomic>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>
#include <variant>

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
    // Called on the world thread after AbortFn throws. The host should quarantine the
    // event for reconciliation; it must not blindly replay a possibly partial abort.
    using HandlerFailureFn = std::function<void(const RegionHandoffInterruption&)>;

    RegionHandoffWorldThreadBridge(EnqueueFn enqueue, AbortFn abort,
                                   HandlerFailureFn on_handler_failure = {})
        : enqueue_(std::move(enqueue)), abort_(std::move(abort)),
          on_handler_failure_(std::move(on_handler_failure)),
          rejected_enqueues_(std::make_shared<std::atomic<std::size_t>>(0)) {
        if (!enqueue_ || !abort_)
            throw std::invalid_argument("invalid region handoff world-thread bridge");
    }

    RegionHandoffControlPlaneDispatcher::TransferInterruptedFn callback() const {
        const auto enqueue = enqueue_;
        const auto abort = abort_;
        const auto rejected = rejected_enqueues_;
        const auto failed = handler_failures_;
        const auto failure_notifications_failed = failure_notification_failures_;
        const auto on_handler_failure = on_handler_failure_;
        return [enqueue, abort, rejected, failed, failure_notifications_failed, on_handler_failure](
                   dwe::core::SessionId session, ServerID peer,
                   std::uint64_t transfer_id, RegionID region,
                   std::uint64_t source_epoch,
                   RegionHandoffInterruptionReason reason) noexcept {
            const RegionHandoffInterruption interruption{
                session, peer, transfer_id, region, source_epoch, reason};
            try {
                if (!enqueue([abort, interruption, failed, failure_notifications_failed,
                              on_handler_failure] {
                        try { abort(interruption); }
                        catch (...) {
                            failed->fetch_add(1, std::memory_order_relaxed);
                            if (on_handler_failure) {
                                try { on_handler_failure(interruption); }
                                catch (...) {
                                    failure_notifications_failed->fetch_add(1, std::memory_order_relaxed);
                                }
                            }
                        }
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
    std::size_t failure_notification_failures() const noexcept {
        return failure_notification_failures_->load(std::memory_order_relaxed);
    }

private:
    EnqueueFn enqueue_;
    AbortFn abort_;
    HandlerFailureFn on_handler_failure_;
    std::shared_ptr<std::atomic<std::size_t>> rejected_enqueues_;
    std::shared_ptr<std::atomic<std::size_t>> handler_failures_{std::make_shared<std::atomic<std::size_t>>(0)};
    std::shared_ptr<std::atomic<std::size_t>> failure_notification_failures_{std::make_shared<std::atomic<std::size_t>>(0)};
};


// Immutable control-plane message copied from the dispatcher consumer to the world thread.
struct RegionHandoffControlMessage {
    dwe::core::SessionId session{0};
    ServerID peer{};
    RegionHandoffWireMessage message;
};

// Bounded, in-memory quarantine for failed world-thread handoff handlers.
// World-thread owned: all methods must be called from the serialized world thread.
// This is deliberately not a durable journal and never executes/replays quarantined work.
enum class RegionHandoffQuarantineResult : std::uint8_t { Stored, Duplicate, Full };

class RegionHandoffFailureQuarantine {
public:
    using Event = std::variant<RegionHandoffInterruption, RegionHandoffControlMessage>;
    struct Record { Event event; };

    explicit RegionHandoffFailureQuarantine(std::size_t capacity = 1024)
        : capacity_(capacity) {
        if (capacity_ == 0)
            throw std::invalid_argument("handoff failure quarantine capacity must be non-zero");
    }

    RegionHandoffQuarantineResult record(const RegionHandoffInterruption& event) {
        for (const auto& item : records_) {
            if (const auto* existing = std::get_if<RegionHandoffInterruption>(&item.event);
                existing && existing->session == event.session &&
                existing->transfer_id == event.transfer_id)
                return RegionHandoffQuarantineResult::Duplicate;
        }
        if (records_.size() >= capacity_) {
            ++dropped_;
            return RegionHandoffQuarantineResult::Full;
        }
        records_.push_back(Record{event});
        return RegionHandoffQuarantineResult::Stored;
    }

    RegionHandoffQuarantineResult record(const RegionHandoffControlMessage& event) {
        for (const auto& item : records_) {
            if (const auto* existing = std::get_if<RegionHandoffControlMessage>(&item.event);
                existing && existing->session == event.session &&
                existing->message.transfer_id == event.message.transfer_id &&
                existing->message.message_sequence == event.message.message_sequence &&
                existing->message.kind == event.message.kind)
                return RegionHandoffQuarantineResult::Duplicate;
        }
        if (records_.size() >= capacity_) {
            ++dropped_;
            return RegionHandoffQuarantineResult::Full;
        }
        records_.push_back(Record{event});
        return RegionHandoffQuarantineResult::Stored;
    }

    const Record* front() const noexcept {
        return records_.empty() ? nullptr : &records_.front();
    }
    bool discard_front() noexcept {
        if (records_.empty()) return false;
        records_.pop_front();
        return true;
    }
    std::size_t size() const noexcept { return records_.size(); }
    std::size_t capacity() const noexcept { return capacity_; }
    std::size_t dropped() const noexcept { return dropped_; }

private:
    std::size_t capacity_;
    std::size_t dropped_{0};
    std::deque<Record> records_;
};

// Queues validated ACK/NACK/STATUS/ABORT messages for serialized world-thread handling.
// The handler must interpret protocol codes explicitly; this bridge does not assign
// semantics to host-defined ACK/NACK reasons or STATUS phases.
class RegionHandoffControlMessageWorldThreadBridge {
public:
    using WorkItem = std::function<void()>;
    using EnqueueFn = std::function<bool(WorkItem)>;
    using HandleFn = std::function<void(const RegionHandoffControlMessage&)>;
    // Called on the world thread after HandleFn throws. The host should quarantine the
    // message and reconcile coordinator state before deciding whether any action is safe.
    using HandlerFailureFn = std::function<void(const RegionHandoffControlMessage&)>;

    RegionHandoffControlMessageWorldThreadBridge(EnqueueFn enqueue, HandleFn handle,
                                                  HandlerFailureFn on_handler_failure = {})
        : enqueue_(std::move(enqueue)), handle_(std::move(handle)),
          on_handler_failure_(std::move(on_handler_failure)),
          rejected_enqueues_(std::make_shared<std::atomic<std::size_t>>(0)) {
        if (!enqueue_ || !handle_)
            throw std::invalid_argument("invalid region handoff control-message bridge");
    }

    RegionHandoffControlPlaneDispatcher::ControlMessageFn callback() const {
        const auto enqueue = enqueue_;
        const auto handle = handle_;
        const auto rejected = rejected_enqueues_;
        const auto failed = handler_failures_;
        const auto failure_notifications_failed = failure_notification_failures_;
        const auto on_handler_failure = on_handler_failure_;
        return [enqueue, handle, rejected, failed, failure_notifications_failed, on_handler_failure](
                   dwe::core::SessionId session, ServerID peer,
                   const RegionHandoffWireMessage& message) noexcept {
            const RegionHandoffControlMessage event{session, peer, message};
            try {
                if (enqueue([handle, event, failed, failure_notifications_failed,
                             on_handler_failure] {
                        try { handle(event); }
                        catch (...) {
                            failed->fetch_add(1, std::memory_order_relaxed);
                            if (on_handler_failure) {
                                try { on_handler_failure(event); }
                                catch (...) {
                                    failure_notifications_failed->fetch_add(1, std::memory_order_relaxed);
                                }
                            }
                        }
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
    std::size_t failure_notification_failures() const noexcept {
        return failure_notification_failures_->load(std::memory_order_relaxed);
    }

private:
    EnqueueFn enqueue_;
    HandleFn handle_;
    HandlerFailureFn on_handler_failure_;
    std::shared_ptr<std::atomic<std::size_t>> rejected_enqueues_;
    std::shared_ptr<std::atomic<std::size_t>> handler_failures_{std::make_shared<std::atomic<std::size_t>>(0)};
    std::shared_ptr<std::atomic<std::size_t>> failure_notification_failures_{std::make_shared<std::atomic<std::size_t>>(0)};
};

} // namespace dwe::world
