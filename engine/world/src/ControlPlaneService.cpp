#include "dwe/world/ControlPlaneService.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace dwe::world {

ControlPlaneService::ControlPlaneService(
    std::unique_ptr<OpenSslMtlsControlPlane> control_plane,
    ControlPlaneServiceLimits service_limits,
    OpenSslMtlsControlPlaneLimits plane_limits)
    : control_plane_(std::move(control_plane)),
      service_limits_(service_limits), plane_limits_(plane_limits) {}

ControlPlaneService::~ControlPlaneService() { stop(); }

bool ControlPlaneService::start() {
    std::lock_guard lock(mutex_);
    const auto poll_events = plane_limits_.max_events_per_poll;
    const auto peers = plane_limits_.max_peers;
    if (started_ || stopping_ || stopped_ || worker_exited_ || !control_plane_ ||
        service_limits_.command_capacity == 0 ||
        service_limits_.max_command_bytes == 0 ||
        service_limits_.poll_interval.count() <= 0 ||
        peers > (std::numeric_limits<std::size_t>::max() - poll_events) / 2) {
        return false;
    }
    const auto manager_events = poll_events + 2 * peers;
    if (manager_events > std::numeric_limits<std::size_t>::max() -
                             service_limits_.command_capacity ||
        service_limits_.event_capacity <
            service_limits_.command_capacity + manager_events) {
        return false;
    }
    started_ = true;
    try {
        worker_ = std::thread(&ControlPlaneService::run, this);
    } catch (...) {
        started_ = false;
        return false;
    }
    return true;
}

void ControlPlaneService::stop() noexcept {
    std::lock_guard stop_lock(stop_mutex_);
    {
        std::lock_guard lock(mutex_);
        if (stopped_) {
            // Still join below if the worker exited independently.
        } else {
            stopping_ = true;
        }
    }
    wake_.notify_all();
    if (worker_.joinable()) worker_.join();
    {
        std::lock_guard lock(mutex_);
        started_ = false;
        stopping_ = false;
        stopped_ = true;
        commands_.clear();
        pending_command_bytes_ = 0;
        pending_command_count_ = 0;
    }
}

bool ControlPlaneService::running() const noexcept {
    std::lock_guard lock(mutex_);
    return started_ && !stopping_ && !worker_exited_;
}

std::size_t ControlPlaneService::command_bytes(const Command& command) noexcept {
    constexpr auto overhead = sizeof(Command);
    if (const auto* connect = std::get_if<ConnectCommand>(&command)) {
        if (connect->host.size() > std::numeric_limits<std::size_t>::max() - overhead ||
            connect->server_name.size() > std::numeric_limits<std::size_t>::max() -
                                              overhead - connect->host.size())
            return std::numeric_limits<std::size_t>::max();
        return overhead + connect->host.size() + connect->server_name.size();
    }
    const auto* send = std::get_if<QueueCommand>(&command);
    if (!send || send->frame.payload.size() >
                     std::numeric_limits<std::size_t>::max() - overhead)
        return std::numeric_limits<std::size_t>::max();
    return overhead + send->frame.payload.size();
}

bool ControlPlaneService::push_command(Command command) {
    const auto bytes = command_bytes(command);
    {

        std::lock_guard lock(mutex_);
        if (!started_ || stopping_ || stopped_ || worker_exited_ ||
            pending_command_count_ >= service_limits_.command_capacity ||
            bytes > service_limits_.max_command_bytes ||
            pending_command_bytes_ > service_limits_.max_command_bytes - bytes)
            return false;
        commands_.push_back(std::move(command));
        pending_command_bytes_ += bytes;
        ++pending_command_count_;
    }
    wake_.notify_one();
    return true;
}

bool ControlPlaneService::connect_peer(std::string host, std::uint16_t port,
                                       ServerID expected_server, std::string server_name) {
    if (host.empty() || port == 0 || !expected_server) return false;
    return push_command(ConnectCommand{
        std::move(host), port, expected_server, std::move(server_name)});
}

bool ControlPlaneService::queue(dwe::core::SessionId session, ServerControlFrame frame) {
    if (session == 0 ||
        plane_limits_.channel.frames.max_frame_bytes < 12u ||
        frame.payload.size() > plane_limits_.channel.frames.max_frame_bytes - 12u ||
        frame.payload.size() > std::numeric_limits<std::uint32_t>::max())
        return false;
    return push_command(QueueCommand{session, std::move(frame)});
}

std::vector<ControlPlaneServiceEvent> ControlPlaneService::drain_events(
    std::size_t max_events) {
    std::vector<ControlPlaneServiceEvent> result;
    if (max_events == 0) return result;
    std::lock_guard lock(mutex_);
    const auto count = std::min(max_events, events_.size());
    result.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        result.push_back(std::move(events_.front()));
        events_.pop_front();
    }
    wake_.notify_one();
    return result;
}

void ControlPlaneService::run() noexcept {
    bool worker_failed = false;
    try {
        for (;;) {
            std::deque<Command> commands;
            {
                std::unique_lock lock(mutex_);
                wake_.wait_for(lock, service_limits_.poll_interval, [this] {
                    return stopping_ ||
                        (!commands_.empty() &&
                         events_.size() <= service_limits_.event_capacity -
                                               service_limits_.command_capacity);
                });
                if (stopping_) break;
                if (events_.size() <= service_limits_.event_capacity -
                                          service_limits_.command_capacity) {
                    commands.swap(commands_);
                }
            }

            for (auto& command : commands) {
                const auto retained_command_bytes = command_bytes(command);
                ControlPlaneServiceEvent rejected;
                rejected.kind = ControlPlaneServiceEventKind::CommandRejected;
                bool failed = false;
                if (auto* connect = std::get_if<ConnectCommand>(&command)) {
                    std::string error;
                    failed = !control_plane_->connect_peer(
                        connect->host, connect->port, connect->expected_server,
                        std::move(connect->server_name), nullptr, &error);
                    rejected.server = connect->expected_server;
                    rejected.message = std::move(error);
                } else if (auto* send = std::get_if<QueueCommand>(&command)) {
                    failed = !control_plane_->queue(send->session, send->frame);
                    rejected.session = send->session;
                    if (failed) rejected.message = "control-plane queue rejected the frame";
                }
                {
                    std::lock_guard lock(mutex_);
                    pending_command_bytes_ = retained_command_bytes <= pending_command_bytes_
                        ? pending_command_bytes_ - retained_command_bytes : 0;
                    if (pending_command_count_ > 0) --pending_command_count_;
                }
                if (failed) {
                    std::lock_guard lock(mutex_);
                    if (events_.size() < service_limits_.event_capacity)
                        events_.push_back(std::move(rejected));
                }
            }

            bool may_poll = false;
            {
                std::lock_guard lock(mutex_);
                const auto required = plane_limits_.max_events_per_poll +
                                      2 * plane_limits_.max_peers;
                may_poll = events_.size() <= service_limits_.event_capacity - required;
            }
            if (!may_poll) continue;

            std::vector<ControlPlaneEvent> batch;
            control_plane_->poll(batch);
            if (!batch.empty()) {
                std::lock_guard lock(mutex_);
                for (auto& event : batch) {
                    ControlPlaneServiceEvent converted;
                    converted.session = event.session;
                    converted.server = event.server;
                    converted.frame = std::move(event.frame);
                    switch (event.kind) {
                        case ControlPlaneEventKind::PeerAuthenticated:
                            converted.kind = ControlPlaneServiceEventKind::PeerAuthenticated;
                            break;
                        case ControlPlaneEventKind::FrameReceived:
                            converted.kind = ControlPlaneServiceEventKind::FrameReceived;
                            break;
                        case ControlPlaneEventKind::PeerDisconnected:
                            converted.kind = ControlPlaneServiceEventKind::PeerDisconnected;
                            break;
                    }
                    events_.push_back(std::move(converted));
                }
            }
        }
    } catch (...) {
        worker_failed = true;
    }

    try {
        control_plane_->close();
    } catch (...) {
        worker_failed = true;
    }

    {
        std::lock_guard lock(mutex_);
        if (worker_failed && events_.size() < service_limits_.event_capacity) {
            ControlPlaneServiceEvent failure;
            failure.kind = ControlPlaneServiceEventKind::WorkerFailed;
            failure.message = "control-plane I/O worker stopped after an internal exception";
            events_.push_back(std::move(failure));
        }
        worker_exited_ = true;
    }
    wake_.notify_all();
}

} // namespace dwe::world
