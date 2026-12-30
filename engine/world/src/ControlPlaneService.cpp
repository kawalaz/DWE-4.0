#include "dwe/world/ControlPlaneService.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace dwe::world {
namespace {
constexpr std::size_t kMaxEventMessageBytes = 512;

bool checked_add(std::size_t left, std::size_t right, std::size_t& result) noexcept {
    if (right > std::numeric_limits<std::size_t>::max() - left) return false;
    result = left + right;
    return true;
}

bool checked_multiply(std::size_t left, std::size_t right,
                      std::size_t& result) noexcept {
    if (left != 0 && right > std::numeric_limits<std::size_t>::max() / left)
        return false;
    result = left * right;
    return true;
}

void bound_message(std::string& message) {
    if (message.size() > kMaxEventMessageBytes) {
        std::string bounded(message.data(), kMaxEventMessageBytes);
        message.swap(bounded);
    }
}

ControlPlaneFailureReason classify_immediate_dial_failure(const std::string& message) {
    if (message.find("TCP connection could not be started") != std::string::npos)
        return ControlPlaneFailureReason::TcpConnect;
    if (message.find("capacity") != std::string::npos ||
        message.find("budget") != std::string::npos)
        return ControlPlaneFailureReason::ResourceLimit;
    if (message.find("identity") != std::string::npos ||
        message.find("ServerID") != std::string::npos)
        return ControlPlaneFailureReason::PeerIdentity;
    return ControlPlaneFailureReason::Unknown;
}

ControlPlanePeerFailureKind peer_failure_kind(ControlPlaneFailureReason reason) noexcept {
    switch (reason) {
        case ControlPlaneFailureReason::TlsHandshake:
            return ControlPlanePeerFailureKind::TlsHandshake;
        case ControlPlaneFailureReason::CertificateVerification:
            return ControlPlanePeerFailureKind::CertificateVerification;
        case ControlPlaneFailureReason::PeerCertificate:
            return ControlPlanePeerFailureKind::PeerCertificate;
        case ControlPlaneFailureReason::PeerIdentity:
            return ControlPlanePeerFailureKind::PeerIdentity;
        case ControlPlaneFailureReason::TcpConnect:
            return ControlPlanePeerFailureKind::TcpConnect;
        case ControlPlaneFailureReason::TcpConnectTimeout:
        case ControlPlaneFailureReason::TlsHandshakeTimeout:
            return ControlPlanePeerFailureKind::Timeout;
        case ControlPlaneFailureReason::HeartbeatTimeout:
            return ControlPlanePeerFailureKind::HeartbeatTimeout;
        case ControlPlaneFailureReason::Protocol:
            return ControlPlanePeerFailureKind::Protocol;
        case ControlPlaneFailureReason::TransportClosed:
            return ControlPlanePeerFailureKind::TransportClosed;
        case ControlPlaneFailureReason::ResourceLimit:
            return ControlPlanePeerFailureKind::ResourceLimit;
        case ControlPlaneFailureReason::AdministrativeShutdown:
            return ControlPlanePeerFailureKind::AdministrativeShutdown;
        case ControlPlaneFailureReason::None:
        case ControlPlaneFailureReason::Unknown:
            return ControlPlanePeerFailureKind::ConnectFailed;
    }
    return ControlPlanePeerFailureKind::ConnectFailed;
}
} // namespace

ControlPlaneService::ControlPlaneService(
    std::unique_ptr<OpenSslMtlsControlPlane> control_plane,
    ControlPlaneServiceLimits service_limits,
    OpenSslMtlsControlPlaneLimits plane_limits)
    : control_plane_(std::move(control_plane)),
      service_limits_(service_limits), plane_limits_(plane_limits),
      reconnect_policy_(service_limits_.reconnect) {}

ControlPlaneService::~ControlPlaneService() { stop(); }

std::size_t ControlPlaneService::manager_event_reserve_bytes() const noexcept {
    const auto manager_events = plane_limits_.max_events_per_poll +
                                3 * plane_limits_.max_peers;
    if (manager_events > std::numeric_limits<std::size_t>::max() /
                             sizeof(ControlPlaneServiceEvent))
        return std::numeric_limits<std::size_t>::max();
    constexpr auto per_event_overhead =
        sizeof(ControlPlaneEvent) + sizeof(ControlPlaneServiceEvent) +
        kMaxEventMessageBytes;
    if (manager_events > std::numeric_limits<std::size_t>::max() /
                             per_event_overhead)
        return std::numeric_limits<std::size_t>::max();
    const auto overhead = manager_events * per_event_overhead;
    if (plane_limits_.max_event_bytes_per_poll >
        std::numeric_limits<std::size_t>::max() - overhead)
        return std::numeric_limits<std::size_t>::max();
    return plane_limits_.max_event_bytes_per_poll + overhead;
}

std::size_t ControlPlaneService::command_event_reserve_bytes() const noexcept {
    std::size_t per_event = 0;
    if (!checked_add(sizeof(ControlPlaneServiceEvent), kMaxEventMessageBytes,
                     per_event))
        return std::numeric_limits<std::size_t>::max();
    std::size_t reserve = 0;
    if (!checked_multiply(service_limits_.command_capacity, per_event, reserve))
        return std::numeric_limits<std::size_t>::max();
    std::size_t worker_failure = 0;
    if (!checked_add(sizeof(ControlPlaneServiceEvent), kMaxEventMessageBytes,
                     worker_failure) ||
        !checked_add(reserve, worker_failure, reserve))
        return std::numeric_limits<std::size_t>::max();
    return reserve;
}

bool ControlPlaneService::start() {
    std::lock_guard lock(mutex_);
    const auto poll_events = plane_limits_.max_events_per_poll;
    const auto peers = plane_limits_.max_peers;
    if (started_ || stopping_ || stopped_ || worker_exited_ || !control_plane_ ||
        service_limits_.command_capacity == 0 ||
        service_limits_.max_command_bytes == 0 ||
        service_limits_.max_desired_peer_bytes == 0 ||
        service_limits_.max_event_bytes == 0 ||
        service_limits_.poll_interval.count() <= 0 ||
        service_limits_.tls_rotation_grace_period.count() < 0 ||
        service_limits_.tls_rotation_grace_period > std::chrono::minutes(5) ||
        !reconnect_policy_.valid() || !(ControlPlaneHeartbeatMonitor(service_limits_.heartbeat).valid()) ||
        service_limits_.heartbeat.max_peers < peers ||
        peers > (std::numeric_limits<std::size_t>::max() - poll_events) / 3) {
        return false;
    }
    const auto manager_events = poll_events + 3 * peers;
    std::size_t required_event_count = 0;
    if (!checked_add(service_limits_.command_capacity, manager_events,
                     required_event_count) ||
        !checked_add(required_event_count, 1, required_event_count)) {
        return false;
    }
    if (required_event_count > service_limits_.event_capacity) return false;

    const auto manager_bytes = manager_event_reserve_bytes();
    const auto command_bytes = command_event_reserve_bytes();
    std::size_t required_event_bytes = 0;
    if (manager_bytes == std::numeric_limits<std::size_t>::max() ||
        command_bytes == std::numeric_limits<std::size_t>::max() ||
        !checked_add(manager_bytes, command_bytes, required_event_bytes) ||
        required_event_bytes > service_limits_.max_event_bytes) {
        return false;
    }

    started_at_ = std::chrono::steady_clock::now();
    stopped_at_ = {};
    worker_failure_message_.clear();
    published_desired_peers_ = 0;
    published_active_desired_peers_ = 0;
    started_ = true;
    try {
        worker_ = std::thread(&ControlPlaneService::run, this);
    } catch (...) {
        started_ = false;
        stopped_at_ = started_at_;
        return false;
    }
    return true;
}

void ControlPlaneService::stop() noexcept {
    std::lock_guard stop_lock(stop_mutex_);
    {
        std::lock_guard lock(mutex_);
        if (!stopped_) stopping_ = true;
    }
    wake_.notify_all();
    if (worker_.joinable()) worker_.join();
    {
        std::lock_guard lock(mutex_);
        // Preserve started_ as a historical lifecycle flag; running() also
        // checks stopping_/worker_exited_, so a stopped service is not running.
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

std::vector<ControlPlanePeerHealth> ControlPlaneService::peer_health() const {
    std::lock_guard lock(mutex_);
    return published_peer_health_;
}

std::optional<AuthenticatedServerPeer> ControlPlaneService::authenticated_peer(
    dwe::core::SessionId session) const {
    if (session == 0) return std::nullopt;
    std::lock_guard lock(mutex_);
    const auto it = published_authenticated_peers_.find(session);
    return it == published_authenticated_peers_.end()
        ? std::nullopt : std::optional<AuthenticatedServerPeer>(it->second);
}

ControlPlaneServiceHealth ControlPlaneService::health() const {
    std::lock_guard lock(mutex_);
    ControlPlaneServiceHealth snapshot;
    snapshot.started = started_;
    snapshot.stopping = stopping_;
    snapshot.stopped = stopped_;
    snapshot.worker_exited = worker_exited_;
    snapshot.worker_failed = !worker_failure_message_.empty();
    snapshot.queued_commands = commands_.size();
    snapshot.pending_commands = pending_command_count_;
    snapshot.pending_command_bytes = pending_command_bytes_;
    snapshot.queued_events = events_.size();
    snapshot.pending_event_bytes = pending_event_bytes_;
    snapshot.command_admission_rejections = command_admission_rejections_;
    snapshot.command_execution_rejections = command_execution_rejections_;
    snapshot.event_queue_high_watermark = event_queue_high_watermark_;
    snapshot.event_bytes_high_watermark = event_bytes_high_watermark_;
    snapshot.desired_peers = published_desired_peers_;
    snapshot.active_desired_peers = published_active_desired_peers_;
    snapshot.reconnect_attempts = published_reconnect_attempts_;
    snapshot.successful_reauthentications = published_successful_reauthentications_;
    snapshot.heartbeat_timeouts = published_heartbeat_timeouts_;
    snapshot.scheduled_retries = published_scheduled_retries_;
    snapshot.peers_with_exhausted_retries = published_exhausted_retry_peers_;
    snapshot.failure_message = worker_failure_message_;
    const auto end = stopped_at_ != std::chrono::steady_clock::time_point{}
        ? stopped_at_ : std::chrono::steady_clock::now();
    if (started_at_ != std::chrono::steady_clock::time_point{} && end >= started_at_)
        snapshot.uptime = std::chrono::duration_cast<std::chrono::milliseconds>(
            end - started_at_);
    return snapshot;
}

std::size_t ControlPlaneService::command_bytes(const Command& command) noexcept {
    constexpr auto overhead = sizeof(Command);
    if (const auto* connect = std::get_if<ConnectCommand>(&command)) {
        if (connect->host.capacity() >
                std::numeric_limits<std::size_t>::max() - overhead ||
            connect->server_name.capacity() >
                std::numeric_limits<std::size_t>::max() - overhead -
                    connect->host.capacity())
            return std::numeric_limits<std::size_t>::max();
        return overhead + connect->host.capacity() + connect->server_name.capacity();
    }
    if (const auto* send = std::get_if<QueueCommand>(&command)) {
        if (send->frame.payload.capacity() >
            std::numeric_limits<std::size_t>::max() - overhead)
            return std::numeric_limits<std::size_t>::max();
        return overhead + send->frame.payload.capacity();
    }
    return overhead;
}

std::size_t ControlPlaneService::event_bytes(
    const ControlPlaneServiceEvent& event) noexcept {
    std::size_t total = sizeof(ControlPlaneServiceEvent);
    if (!checked_add(total, event.frame.payload.capacity(), total) ||
        !checked_add(total, event.message.capacity(), total))
        return std::numeric_limits<std::size_t>::max();
    return total;
}

bool ControlPlaneService::push_command(Command command) {
    const auto bytes = command_bytes(command);
    {
        std::lock_guard lock(mutex_);
        if (!started_ || stopping_ || stopped_ || worker_exited_ ||
            pending_command_count_ >= service_limits_.command_capacity ||
            bytes > service_limits_.max_command_bytes ||
            pending_command_bytes_ > service_limits_.max_command_bytes - bytes) {
            ++command_admission_rejections_;
            return false;
        }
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
    if (session == 0 || frame.kind == ServerControlFrameKind::Heartbeat ||
        plane_limits_.channel.frames.max_frame_bytes < 12u ||
        frame.payload.size() > plane_limits_.channel.frames.max_frame_bytes - 12u ||
        frame.payload.size() > std::numeric_limits<std::uint32_t>::max())
        return false;
    return push_command(QueueCommand{session, std::move(frame)});
}

bool ControlPlaneService::remove_peer(ServerID server) {
    if (!server) return false;
    return push_command(RemovePeerCommand{server});
}

bool ControlPlaneService::retire_peer(ServerID server) {
    if (!server) return false;
    return push_command(RetirePeerCommand{server});
}

bool ControlPlaneService::abort_inbound_peer(ServerID server) {
    if (!server) return false;
    return push_command(AbortInboundPeerCommand{server});
}

bool ControlPlaneService::rotate_tls_contexts(
    SSL_CTX* server_context, SSL_CTX* client_context) {
    if (!server_context && !client_context) return false;
    if (server_context && SSL_CTX_up_ref(server_context) != 1) return false;
    if (client_context && SSL_CTX_up_ref(client_context) != 1) {
        SSL_CTX_free(server_context);
        return false;
    }
    return push_command(RotateContextsCommand{server_context, client_context});
}

std::vector<ControlPlaneServiceEvent> ControlPlaneService::drain_events(
    std::size_t max_events) {
    std::vector<ControlPlaneServiceEvent> result;
    if (max_events == 0) return result;
    std::lock_guard lock(mutex_);
    const auto count = std::min(max_events, events_.size());
    result.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        pending_event_bytes_ -= event_bytes(events_.front());
        result.push_back(std::move(events_.front()));
        events_.pop_front();
    }
    wake_.notify_one();
    return result;
}

void ControlPlaneService::run() noexcept {
    bool worker_failed = false;
    std::uint64_t reconnect_attempts = 0;
    std::uint64_t successful_reauthentications = 0;
    std::uint64_t heartbeat_timeouts = 0;
    ControlPlaneHeartbeatMonitor heartbeat_monitor(service_limits_.heartbeat);
    const auto publish_reconnect_health = [this, &reconnect_attempts,
                                           &successful_reauthentications,
                                           &heartbeat_timeouts] {
        std::lock_guard lock(mutex_);
        published_reconnect_attempts_ = reconnect_attempts;
        published_successful_reauthentications_ = successful_reauthentications;
        published_heartbeat_timeouts_ = heartbeat_timeouts;
        published_scheduled_retries_ = reconnect_policy_.scheduled_retry_count();
        published_exhausted_retry_peers_ = reconnect_policy_.exhausted_peer_count();
    };
    try {
        for (;;) {
            std::deque<Command> commands;
            {
                std::unique_lock lock(mutex_);
                const auto manager_reserve = manager_event_reserve_bytes();
                const auto command_reserve = command_event_reserve_bytes();
                std::size_t combined_reserve = 0;
                const bool valid_reserve =
                    checked_add(manager_reserve, command_reserve, combined_reserve) &&
                    combined_reserve <= service_limits_.max_event_bytes;
                wake_.wait_for(lock, service_limits_.poll_interval, [this, valid_reserve,
                    combined_reserve] {
                    const auto manager_events = plane_limits_.max_events_per_poll +
                                                3 * plane_limits_.max_peers;
                    return stopping_ || (valid_reserve && !commands_.empty() &&
                        events_.size() <= service_limits_.event_capacity -
                            service_limits_.command_capacity - manager_events - 1 &&
                        pending_event_bytes_ <=
                            service_limits_.max_event_bytes - combined_reserve);
                });
                if (stopping_) break;
                const auto manager_events = plane_limits_.max_events_per_poll +
                                            3 * plane_limits_.max_peers;
                if (valid_reserve && !commands_.empty() &&
                    events_.size() <= service_limits_.event_capacity -
                        service_limits_.command_capacity - manager_events - 1 &&
                    pending_event_bytes_ <=
                        service_limits_.max_event_bytes - combined_reserve) {
                    commands.swap(commands_);
                }
            }

            for (auto& command : commands) {
                const auto retained_command_bytes = command_bytes(command);
                ControlPlaneServiceEvent rejected;
                rejected.kind = ControlPlaneServiceEventKind::CommandRejected;
                bool failed = false;
                if (auto* connect = std::get_if<ConnectCommand>(&command)) {
                    const auto key = connect->expected_server.value;
                    std::string error;
                    bool retryable = false;
                    dwe::core::SessionId session = 0;
                    if (desired_sessions_.find(key) != desired_sessions_.end()) {
                        failed = true;
                        error = "an outbound session for this ServerID is already active";
                    } else if (desired_peers_.find(key) == desired_peers_.end() &&
                               desired_peers_.size() >= plane_limits_.max_peers) {
                        failed = true;
                        error = "desired outbound peer capacity is exhausted";
                    } else {
                        DesiredPeer desired{
                            connect->host, connect->port, connect->server_name};
                        constexpr auto entry_overhead =
                            sizeof(std::pair<const std::uint64_t, DesiredPeer>);
                        std::size_t retained_bytes = entry_overhead;
                        const auto existing = desired_peers_.find(key);
                        std::size_t old_bytes = 0;
                        const bool valid_old_bytes = existing == desired_peers_.end() ||
                            (checked_add(old_bytes, entry_overhead, old_bytes) &&
                             checked_add(old_bytes, existing->second.host.capacity(), old_bytes) &&
                             checked_add(old_bytes, existing->second.server_name.capacity(), old_bytes));
                        const bool valid_bytes =
                            checked_add(retained_bytes, desired.host.capacity(), retained_bytes) &&
                            checked_add(retained_bytes, desired.server_name.capacity(), retained_bytes);
                        if (!valid_old_bytes || !valid_bytes || old_bytes > desired_peer_bytes_ ||
                            retained_bytes > service_limits_.max_desired_peer_bytes ||
                            desired_peer_bytes_ - old_bytes >
                                service_limits_.max_desired_peer_bytes - retained_bytes) {
                            failed = true;
                            error = "desired outbound endpoint memory budget is exhausted";
                        } else {
                            desired_peer_bytes_ -= old_bytes;
                            desired_peer_bytes_ += retained_bytes;
                            desired_peers_[key] = std::move(desired);
                            failed = !control_plane_->connect_peer(
                                connect->host, connect->port, connect->expected_server,
                                connect->server_name, &session, &error, &retryable);
                            if (!failed) {
                                desired_sessions_[key] = session;
                                reconnect_policy_.forget(connect->expected_server);
                            } else if (retryable) {
                                reconnect_policy_.schedule_retry(connect->expected_server);
                            } else {
                                reconnect_policy_.forget(connect->expected_server);
                            }
                        }
                    }
                    rejected.server = connect->expected_server;
                    rejected.retryable = retryable;
                    if (failed) {
                        rejected.failure_reason = classify_immediate_dial_failure(error);
                        rejected.message = error;
                    }
                    if (failed && desired_peers_.find(key) != desired_peers_.end()) {
                        // Keep diagnostics bounded by the desired-peer table. Rejected
                        // attempts for arbitrary unknown ServerIDs must not grow this map.
                        auto& diagnostics = peer_diagnostics_[key];
                        ++diagnostics.connect_failure_count;
                        diagnostics.last_failure_reason = rejected.failure_reason;
                        diagnostics.last_failure = peer_failure_kind(rejected.failure_reason);
                        diagnostics.last_failure_retryable = retryable;
                        diagnostics.last_failure_at = OutboundPeerReconnectPolicy::Clock::now();
                        diagnostics.last_failure_message = error.empty()
                            ? (retryable
                                ? "outbound dial was rejected by the transport (retryable)"
                                : "outbound dial failed before authentication (permanent)")
                            : error;
                    }
                    bound_message(rejected.message);
                } else if (auto* send = std::get_if<QueueCommand>(&command)) {
                    failed = !control_plane_->queue(send->session, send->frame);
                    rejected.session = send->session;
                    if (failed) rejected.message = "control-plane queue rejected the frame";
                } else if (auto* rotate = std::get_if<RotateContextsCommand>(&command)) {
                    std::string error;
                    failed = !control_plane_->rotate_contexts(
                        rotate->server_context, rotate->client_context, &error);
                    rejected.kind = ControlPlaneServiceEventKind::TlsContextsRotated;
                    if (failed) {
                        rejected.message = error;
                    } else {
                        std::size_t scheduled_outbound = 0;
                        std::size_t scheduled_inbound = 0;
                        const auto deadline = OutboundPeerReconnectPolicy::Clock::now() +
                            service_limits_.tls_rotation_grace_period;
                        if (rotate->client_context) {
                            for (const auto& [key, session] : authenticated_sessions_) {
                                const auto active = desired_sessions_.find(key);
                                if (active == desired_sessions_.end() ||
                                    active->second != session ||
                                    retiring_sessions_.contains(key))
                                    continue;
                                pending_tls_retirements_[key] = {session, deadline};
                                ++scheduled_outbound;
                            }
                        }
                        if (rotate->server_context) {
                            for (const auto& [session, server] : inbound_sessions_) {
                                pending_inbound_tls_retirements_[session] = {session, deadline, server};
                                ++scheduled_inbound;
                            }
                        }
                        rejected.message = "TLS contexts rotated; scheduled graceful retirement of " +
                            std::to_string(scheduled_outbound) + " authenticated outbound session(s) and " +
                            std::to_string(scheduled_inbound) + " authenticated inbound session(s) after " +
                            std::to_string(service_limits_.tls_rotation_grace_period.count()) +
                            " ms grace period";
                    }
                    bound_message(rejected.message);
                } else if (auto* retire = std::get_if<RetirePeerCommand>(&command)) {
                    rejected.server = retire->server;
                    const auto key = retire->server.value;
                    const auto desired = desired_peers_.find(key);
                    const auto active = desired_sessions_.find(key);
                    const auto authenticated = authenticated_sessions_.find(key);
                    if (desired == desired_peers_.end() ||
                        active == desired_sessions_.end() ||
                        authenticated == authenticated_sessions_.end() ||
                        authenticated->second != active->second ||
                        !control_plane_->retire_peer(active->second)) {
                        failed = true;
                        rejected.message = "desired peer has no authenticated session to retire";
                    } else {
                        heartbeat_monitor.disconnected(active->second);
                        pending_tls_retirements_.erase(key);
                        retiring_sessions_[key] = active->second;
                        rejected.session = active->second;
                        rejected.kind = ControlPlaneServiceEventKind::PeerRetirementStarted;
                        rejected.message = "TLS session retirement started; desired peer will reconnect";
                    }
                    bound_message(rejected.message);
                } else if (auto* abort = std::get_if<AbortInboundPeerCommand>(&command)) {
                    rejected.server = abort->server;
                    const auto inbound = std::find_if(
                        inbound_sessions_.begin(), inbound_sessions_.end(),
                        [&](const auto& entry) { return entry.second == abort->server; });
                    if (inbound == inbound_sessions_.end() ||
                        !control_plane_->close_peer(inbound->first)) {
                        failed = true;
                        rejected.message = "inbound peer has no active authenticated session to abort";
                    } else {
                        rejected.session = inbound->first;
                        heartbeat_monitor.disconnected(inbound->first);
                        pending_inbound_tls_retirements_.erase(inbound->first);
                        inbound_sessions_.erase(inbound);
                        rejected.kind = ControlPlaneServiceEventKind::PeerDisconnected;
                        rejected.failure_reason = ControlPlaneFailureReason::TransportClosed;
                        rejected.message = "inbound peer transport was force-closed without TLS close_notify";
                    }
                    bound_message(rejected.message);
                } else if (auto* remove = std::get_if<RemovePeerCommand>(&command)) {
                    rejected.server = remove->server;
                    const auto key = remove->server.value;
                    const auto desired = desired_peers_.find(key);
                    if (desired == desired_peers_.end()) {
                        failed = true;
                        rejected.message = "desired peer is not registered";
                    } else {
                        const auto retained_bytes =
                            sizeof(std::pair<const std::uint64_t, DesiredPeer>) +
                            desired->second.host.capacity() +
                            desired->second.server_name.capacity();
                        desired_peer_bytes_ = retained_bytes <= desired_peer_bytes_
                            ? desired_peer_bytes_ - retained_bytes : 0;
                        desired_peers_.erase(desired);
                        peer_diagnostics_.erase(key);
                        reconnect_policy_.forget(remove->server);
                        authenticated_sessions_.erase(key);
                        retiring_sessions_.erase(key);
                        pending_tls_retirements_.erase(key);
                        const auto active = desired_sessions_.find(key);
                        if (active != desired_sessions_.end()) {
                            rejected.session = active->second;
                            (void)control_plane_->close_peer(active->second);
                            desired_sessions_.erase(active);
                        }
                        rejected.kind = ControlPlaneServiceEventKind::PeerRemoved;
                    }
                }
                {
                    std::lock_guard lock(mutex_);
                    pending_command_bytes_ = retained_command_bytes <= pending_command_bytes_
                        ? pending_command_bytes_ - retained_command_bytes : 0;
                    if (pending_command_count_ > 0) --pending_command_count_;
                    if (failed || rejected.kind == ControlPlaneServiceEventKind::PeerRemoved ||
                        rejected.kind == ControlPlaneServiceEventKind::PeerRetirementStarted ||
                        rejected.kind == ControlPlaneServiceEventKind::PeerDisconnected ||
                        rejected.kind == ControlPlaneServiceEventKind::TlsContextsRotated) {
                        if (failed) {
                            ++command_execution_rejections_;
                            rejected.kind = ControlPlaneServiceEventKind::CommandRejected;
                        }
                        const auto bytes = event_bytes(rejected);
                        if (events_.size() < service_limits_.event_capacity &&
                            bytes <= service_limits_.max_event_bytes - pending_event_bytes_) {
                            pending_event_bytes_ += bytes;
                            events_.push_back(std::move(rejected));
                            event_queue_high_watermark_ = std::max(
                                event_queue_high_watermark_, events_.size());
                            event_bytes_high_watermark_ = std::max(
                                event_bytes_high_watermark_, pending_event_bytes_);
                        } else {
                            worker_failed = true;
                        }
                    }
                }
            }

            {
                std::lock_guard lock(mutex_);
                published_desired_peers_ = desired_peers_.size();
                published_active_desired_peers_ = desired_sessions_.size();
            }

            bool may_poll = false;
            {
                std::lock_guard lock(mutex_);
                const auto required = plane_limits_.max_events_per_poll +
                                      3 * plane_limits_.max_peers;
                const auto reserve_bytes = manager_event_reserve_bytes();
                may_poll = events_.size() <= service_limits_.event_capacity -
                                                   required - 1 &&
                    reserve_bytes <= service_limits_.max_event_bytes &&
                    pending_event_bytes_ <=
                        service_limits_.max_event_bytes - reserve_bytes -
                            (sizeof(ControlPlaneServiceEvent) + kMaxEventMessageBytes);
            }
            if (!may_poll) continue;

            // Publish retirement initiation through the same bounded event queue used by
            // explicit RetirePeerCommand. The reconnect dispatcher must unbind the old
            // authenticated session before its asynchronous TLS close completes.
            const auto publish_rotation_retirement = [&](dwe::core::SessionId session,
                                                          ServerID server) {
                ControlPlaneServiceEvent event;
                event.kind = ControlPlaneServiceEventKind::PeerRetirementStarted;
                event.session = session;
                event.server = server;
                event.message = "TLS context rotation grace period elapsed; session retirement started";
                bound_message(event.message);
                const auto bytes = event_bytes(event);
                std::lock_guard lock(mutex_);
                if (events_.size() >= service_limits_.event_capacity ||
                    bytes > service_limits_.max_event_bytes - pending_event_bytes_) {
                    worker_failed = true;
                    return;
                }
                pending_event_bytes_ += bytes;
                events_.push_back(std::move(event));
                event_queue_high_watermark_ = std::max(event_queue_high_watermark_, events_.size());
                event_bytes_high_watermark_ = std::max(event_bytes_high_watermark_, pending_event_bytes_);
            };

            // Retire only exact authenticated sessions captured after context rotation.
            // Inbound candidates are keyed by SessionId; outbound candidates also revalidate ServerID.
            const auto retirement_now = OutboundPeerReconnectPolicy::Clock::now();
            for (auto it = pending_tls_retirements_.begin();
                 it != pending_tls_retirements_.end();) {
                if (it->second.deadline > retirement_now) {
                    ++it;
                    continue;
                }
                const auto key = it->first;
                const auto session = it->second.session;
                const auto active = desired_sessions_.find(key);
                const auto authenticated = authenticated_sessions_.find(key);
                if (active == desired_sessions_.end() || active->second != session ||
                    authenticated == authenticated_sessions_.end() ||
                    authenticated->second != session || retiring_sessions_.contains(key)) {
                    it = pending_tls_retirements_.erase(it);
                    continue;
                }
                if (control_plane_->retire_peer(session)) {
                    heartbeat_monitor.disconnected(session);
                    retiring_sessions_[key] = session;
                    publish_rotation_retirement(session, ServerID{key});
                }
                it = pending_tls_retirements_.erase(it);
            }
            for (auto it = pending_inbound_tls_retirements_.begin();
                 it != pending_inbound_tls_retirements_.end();) {
                if (it->second.deadline > retirement_now) {
                    ++it;
                    continue;
                }
                const auto session = it->first;
                const auto inbound = inbound_sessions_.find(session);
                if (inbound == inbound_sessions_.end() ||
                    inbound->second != it->second.server) {
                    it = pending_inbound_tls_retirements_.erase(it);
                    continue;
                }
                if (control_plane_->retire_peer(session)) {
                    heartbeat_monitor.disconnected(session);
                    inbound_sessions_.erase(inbound);
                    publish_rotation_retirement(session, it->second.server);
                }
                it = pending_inbound_tls_retirements_.erase(it);
            }

            std::vector<ControlPlaneEvent> batch;
            control_plane_->poll(batch);
            const auto retry_now = OutboundPeerReconnectPolicy::Clock::now();

            // Heartbeat frames are consumed by the service and never leak into the
            // host event stream. All authenticated peers (inbound and outbound) are
            // monitored; only desired outbound peers participate in reconnect policy.
            std::vector<ControlPlaneEvent> application_batch;
            application_batch.reserve(batch.size());
            std::vector<dwe::core::SessionId> heartbeat_timeout_sessions;
            for (auto& event : batch) {
                if (event.kind == ControlPlaneEventKind::PeerAuthenticated) {
                    if (!heartbeat_monitor.authenticated(event.session, event.server, retry_now)) {
                        if (control_plane_->close_peer(event.session)) {
                            ControlPlaneEvent disconnected;
                            disconnected.kind = ControlPlaneEventKind::PeerDisconnected;
                            disconnected.session = event.session;
                            disconnected.server = event.server;
                            disconnected.failure_reason = ControlPlaneFailureReason::ResourceLimit;
                            disconnected.diagnostic = "heartbeat monitor peer capacity is exhausted";
                            application_batch.push_back(std::move(disconnected));
                        }
                    } else {
                        const auto desired = desired_sessions_.find(event.server.value);
                        if (desired == desired_sessions_.end() || desired->second != event.session)
                            inbound_sessions_[event.session] = event.server;
                        application_batch.push_back(std::move(event));
                    }
                    continue;
                }
                if (event.kind == ControlPlaneEventKind::PeerDisconnected ||
                    event.kind == ControlPlaneEventKind::PeerConnectFailed) {
                    heartbeat_monitor.disconnected(event.session);
                    inbound_sessions_.erase(event.session);
                    pending_inbound_tls_retirements_.erase(event.session);
                    application_batch.push_back(std::move(event));
                    continue;
                }
                if (event.kind != ControlPlaneEventKind::FrameReceived ||
                    event.frame.kind != ServerControlFrameKind::Heartbeat) {
                    application_batch.push_back(std::move(event));
                    continue;
                }

                ServerControlFrame response;
                const auto frame_result = heartbeat_monitor.on_frame(
                    event.session, event.frame, &response, retry_now);
                if (frame_result == ControlPlaneHeartbeatFrameResult::PongRequired) {
                    if (!control_plane_->queue(event.session, response) &&
                        control_plane_->close_peer(event.session)) {
                        heartbeat_monitor.disconnected(event.session);
                        ControlPlaneEvent disconnected;
                        disconnected.kind = ControlPlaneEventKind::PeerDisconnected;
                        disconnected.session = event.session;
                        disconnected.server = event.server;
                        disconnected.failure_reason = ControlPlaneFailureReason::TransportClosed;
                        disconnected.diagnostic = "failed to queue heartbeat response";
                        application_batch.push_back(std::move(disconnected));
                    }
                } else if (frame_result == ControlPlaneHeartbeatFrameResult::TimedOut &&
                           control_plane_->close_peer(event.session)) {
                    ++heartbeat_timeouts;
                    heartbeat_timeout_sessions.push_back(event.session);
                    heartbeat_monitor.disconnected(event.session);
                    ControlPlaneEvent disconnected;
                    disconnected.kind = ControlPlaneEventKind::PeerDisconnected;
                    disconnected.session = event.session;
                    disconnected.server = event.server;
                    disconnected.failure_reason = ControlPlaneFailureReason::HeartbeatTimeout;
                    disconnected.diagnostic = "peer sent its heartbeat response after the deadline";
                    application_batch.push_back(std::move(disconnected));
                } else if (frame_result == ControlPlaneHeartbeatFrameResult::Invalid &&
                           control_plane_->close_peer(event.session)) {
                    heartbeat_monitor.disconnected(event.session);
                    ControlPlaneEvent disconnected;
                    disconnected.kind = ControlPlaneEventKind::PeerDisconnected;
                    disconnected.session = event.session;
                    disconnected.server = event.server;
                    disconnected.failure_reason = ControlPlaneFailureReason::Protocol;
                    disconnected.diagnostic = "peer sent an invalid heartbeat frame";
                    application_batch.push_back(std::move(disconnected));
                }
                // A valid pong is consumed; a valid ping is answered above.
            }

            for (const auto& action : heartbeat_monitor.poll(retry_now)) {
                if (!action.timed_out &&
                    control_plane_->queue(action.session, action.frame))
                    continue;
                if (control_plane_->close_peer(action.session)) {
                    if (action.timed_out) {
                        ++heartbeat_timeouts;
                        heartbeat_timeout_sessions.push_back(action.session);
                    }
                    heartbeat_monitor.disconnected(action.session);
                    ControlPlaneEvent disconnected;
                    disconnected.kind = ControlPlaneEventKind::PeerDisconnected;
                    disconnected.session = action.session;
                    disconnected.server = action.server;
                    disconnected.failure_reason = action.timed_out
                        ? ControlPlaneFailureReason::HeartbeatTimeout
                        : ControlPlaneFailureReason::TransportClosed;
                    disconnected.diagnostic = action.timed_out
                        ? "peer missed the heartbeat response deadline"
                        : "failed to queue heartbeat ping";
                    application_batch.push_back(std::move(disconnected));
                }
            }
            batch.swap(application_batch);

            for (const auto& event : batch) {
                const auto key = event.server.value;
                auto active = desired_sessions_.find(key);
                if (event.kind == ControlPlaneEventKind::PeerAuthenticated) {
                    if (active == desired_sessions_.end() &&
                        desired_peers_.find(key) != desired_peers_.end()) {
                        active = desired_sessions_.emplace(key, event.session).first;
                    }
                    if (active != desired_sessions_.end() && active->second == event.session) {
                        if (reconnect_policy_.retry_count(event.server) != 0)
                            ++successful_reauthentications;
                        reconnect_policy_.mark_connected(event.server);
                        authenticated_sessions_[key] = event.session;
                    }
                    continue;
                }
                if (active == desired_sessions_.end() || active->second != event.session)
                    continue;
                auto& diagnostics = peer_diagnostics_[key];
                if (event.kind == ControlPlaneEventKind::PeerDisconnected) {
                    const auto pending_retirement = pending_tls_retirements_.find(key);
                    if (pending_retirement != pending_tls_retirements_.end() &&
                        pending_retirement->second.session == event.session)
                        pending_tls_retirements_.erase(pending_retirement);
                    const bool heartbeat_timeout =
                        std::find(heartbeat_timeout_sessions.begin(),
                                  heartbeat_timeout_sessions.end(), event.session) !=
                        heartbeat_timeout_sessions.end();
                    if (heartbeat_timeout) {
                        ++diagnostics.heartbeat_timeout_count;
                        diagnostics.last_failure = ControlPlanePeerFailureKind::HeartbeatTimeout;
                        diagnostics.last_failure_reason = event.failure_reason;
                        diagnostics.last_ssl_error = 0;
                        diagnostics.last_native_error = 0;
                        diagnostics.last_openssl_error = 0;
                        diagnostics.last_certificate_verify_result = X509_V_OK;
                        diagnostics.last_failure_message =
                            "peer missed the heartbeat response deadline";
                    } else {
                        ++diagnostics.disconnect_count;
                        if (event.failure_reason != ControlPlaneFailureReason::None) {
                            diagnostics.last_failure = peer_failure_kind(event.failure_reason);
                            diagnostics.last_failure_reason = event.failure_reason;
                            diagnostics.last_ssl_error = event.ssl_error;
                            diagnostics.last_native_error = event.native_error;
                            diagnostics.last_openssl_error = event.openssl_error;
                            diagnostics.last_certificate_verify_result =
                                event.certificate_verify_result;
                            diagnostics.last_failure_message = event.diagnostic.empty()
                                ? "authenticated control-plane session disconnected"
                                : event.diagnostic;
                        } else {
                            diagnostics.last_failure = ControlPlanePeerFailureKind::ConnectionLost;
                            diagnostics.last_failure_reason = ControlPlaneFailureReason::None;
                            diagnostics.last_ssl_error = 0;
                            diagnostics.last_native_error = 0;
                            diagnostics.last_openssl_error = 0;
                            diagnostics.last_certificate_verify_result = X509_V_OK;
                            diagnostics.last_failure_message =
                                "authenticated control-plane session disconnected";
                        }
                    }
                    const bool retryable_disconnect =
                        event.failure_reason != ControlPlaneFailureReason::Protocol;
                    diagnostics.last_failure_retryable = retryable_disconnect;
                    diagnostics.last_failure_at = retry_now;
                    authenticated_sessions_.erase(key);
                    retiring_sessions_.erase(key);
                    desired_sessions_.erase(active);
                    if (retryable_disconnect)
                        reconnect_policy_.schedule_retry(event.server, retry_now);
                    else
                        reconnect_policy_.forget(event.server);
                } else if (event.kind == ControlPlaneEventKind::PeerConnectFailed) {
                    const auto pending_retirement = pending_tls_retirements_.find(key);
                    if (pending_retirement != pending_tls_retirements_.end() &&
                        pending_retirement->second.session == event.session)
                        pending_tls_retirements_.erase(pending_retirement);
                    ++diagnostics.connect_failure_count;
                    diagnostics.last_failure = peer_failure_kind(event.failure_reason);
                    diagnostics.last_failure_reason = event.failure_reason;
                    diagnostics.last_ssl_error = event.ssl_error;
                    diagnostics.last_native_error = event.native_error;
                    diagnostics.last_openssl_error = event.openssl_error;
                    diagnostics.last_certificate_verify_result =
                        event.certificate_verify_result;
                    diagnostics.last_failure_retryable = event.retryable;
                    diagnostics.last_failure_at = retry_now;
                    diagnostics.last_failure_message = event.diagnostic.empty()
                        ? (event.retryable
                            ? "outbound connection failed before authentication (retryable)"
                            : "outbound connection failed before authentication (permanent)")
                        : event.diagnostic;
                    authenticated_sessions_.erase(key);
                    desired_sessions_.erase(active);
                    if (event.retryable)
                        reconnect_policy_.schedule_retry(event.server, retry_now);
                    else
                        reconnect_policy_.forget(event.server);
                }
            }

            // Consume due retries only on the I/O owner thread. A retry is dispatched
            // once; transient immediate dial failures schedule the next bounded delay.
            for (const auto& [key, desired] : desired_peers_) {
                if (desired_sessions_.find(key) != desired_sessions_.end()) continue;
                const ServerID server{key};
                if (!reconnect_policy_.take_due_retry(server, retry_now)) continue;
                ++reconnect_attempts;
                dwe::core::SessionId session = 0;
                std::string error;
                bool retryable = false;
                if (control_plane_->connect_peer(desired.host, desired.port, server,
                        desired.server_name, &session, &error, &retryable)) {
                    desired_sessions_[key] = session;
                    authenticated_sessions_.erase(key);
                } else {
                    auto& diagnostics = peer_diagnostics_[key];
                    ++diagnostics.connect_failure_count;
                    diagnostics.last_failure_reason = classify_immediate_dial_failure(error);
                    diagnostics.last_failure = peer_failure_kind(diagnostics.last_failure_reason);
                    diagnostics.last_failure_retryable = retryable;
                    diagnostics.last_failure_at = retry_now;
                    diagnostics.last_failure_message = error.empty()
                        ? (retryable
                            ? "retry dial failed before authentication (retryable)"
                            : "retry dial failed before authentication (permanent)")
                        : error;
                    if (retryable)
                        reconnect_policy_.schedule_retry(server, retry_now);
                    else
                        reconnect_policy_.forget(server);
                }
            }

            publish_reconnect_health();
            {
                const auto snapshot_now = OutboundPeerReconnectPolicy::Clock::now();
                std::vector<ControlPlanePeerHealth> peer_snapshot;
                peer_snapshot.reserve(desired_peers_.size());
                for (const auto& [key, desired] : desired_peers_) {
                    (void)desired;
                    ControlPlanePeerHealth peer;
                    peer.server = ServerID{key};
                    peer.retry_attempts = reconnect_policy_.retry_count(peer.server);
                    const auto diagnostic = peer_diagnostics_.find(key);
                    if (diagnostic != peer_diagnostics_.end()) {
                        peer.disconnect_count = diagnostic->second.disconnect_count;
                        peer.connect_failure_count = diagnostic->second.connect_failure_count;
                        peer.heartbeat_timeout_count = diagnostic->second.heartbeat_timeout_count;
                        peer.last_failure = diagnostic->second.last_failure;
                        peer.last_failure_reason = diagnostic->second.last_failure_reason;
                        peer.last_ssl_error = diagnostic->second.last_ssl_error;
                        peer.last_native_error = diagnostic->second.last_native_error;
                        peer.last_openssl_error = diagnostic->second.last_openssl_error;
                        peer.last_certificate_verify_result =
                            diagnostic->second.last_certificate_verify_result;
                        peer.last_failure_retryable = diagnostic->second.last_failure_retryable;
                        peer.last_failure_message = diagnostic->second.last_failure_message;
                        if (diagnostic->second.last_failure_at !=
                            std::chrono::steady_clock::time_point{} &&
                            snapshot_now >= diagnostic->second.last_failure_at) {
                            peer.last_failure_age =
                                std::chrono::duration_cast<std::chrono::milliseconds>(
                                    snapshot_now - diagnostic->second.last_failure_at);
                        }
                    }
                    const auto active = desired_sessions_.find(key);
                    if (active != desired_sessions_.end()) {
                        peer.session = active->second;
                        const auto authenticated = authenticated_sessions_.find(key);
                        const auto retiring = retiring_sessions_.find(key);
                        if (retiring != retiring_sessions_.end() &&
                            retiring->second == active->second)
                            peer.state = ControlPlanePeerState::Retiring;
                        else
                            peer.state = authenticated != authenticated_sessions_.end() &&
                                         authenticated->second == active->second
                                ? ControlPlanePeerState::Connected
                                : ControlPlanePeerState::Connecting;
                    } else if (const auto due = reconnect_policy_.next_attempt(peer.server)) {
                        peer.state = ControlPlanePeerState::RetryScheduled;
                        if (*due > snapshot_now)
                            peer.retry_in = std::chrono::duration_cast<std::chrono::milliseconds>(
                                *due - snapshot_now);
                    } else if (reconnect_policy_.exhausted(peer.server)) {
                        peer.state = ControlPlanePeerState::RetryExhausted;
                    } else {
                        peer.state = ControlPlanePeerState::Failed;
                    }
                    peer_snapshot.push_back(peer);
                }
                std::sort(peer_snapshot.begin(), peer_snapshot.end(),
                    [](const auto& left, const auto& right) {
                        return left.server.value < right.server.value;
                    });
                std::unordered_map<dwe::core::SessionId, AuthenticatedServerPeer>
                    authenticated_snapshot;
                authenticated_snapshot.reserve(inbound_sessions_.size() +
                                               authenticated_sessions_.size());
                for (const auto& [session, server] : inbound_sessions_)
                    authenticated_snapshot.emplace(
                        session, AuthenticatedServerPeer{session, server});
                for (const auto& [server, session] : authenticated_sessions_)
                    authenticated_snapshot.emplace(
                        session, AuthenticatedServerPeer{session, ServerID{server}});
                std::lock_guard lock(mutex_);
                published_peer_health_ = std::move(peer_snapshot);
                published_authenticated_peers_ = std::move(authenticated_snapshot);
            }

            if (!batch.empty()) {
                std::vector<ControlPlaneServiceEvent> converted_batch;
                converted_batch.reserve(batch.size());
                std::size_t batch_bytes = 0;
                for (auto& event : batch) {
                    ControlPlaneServiceEvent converted;
                    converted.session = event.session;
                    converted.server = event.server;
                    converted.frame = std::move(event.frame);
                    converted.message = std::move(event.diagnostic);
                    converted.retryable = event.retryable;
                    converted.failure_reason = event.failure_reason;
                    converted.ssl_error = event.ssl_error;
                    converted.native_error = event.native_error;
                    converted.openssl_error = event.openssl_error;
                    converted.certificate_verify_result = event.certificate_verify_result;
                    bound_message(converted.message);
                    switch (event.kind) {
                        case ControlPlaneEventKind::PeerAuthenticated:
                            converted.kind = ControlPlaneServiceEventKind::PeerAuthenticated;
                            break;
                        case ControlPlaneEventKind::FrameReceived:
                            converted.kind = ControlPlaneServiceEventKind::FrameReceived;
                            break;
                        case ControlPlaneEventKind::PeerDisconnected:
                            converted.kind = event.failure_reason == ControlPlaneFailureReason::AdministrativeShutdown
                                ? ControlPlaneServiceEventKind::PeerRetired
                                : ControlPlaneServiceEventKind::PeerDisconnected;
                            break;
                        case ControlPlaneEventKind::PeerConnectFailed:
                            converted.kind = ControlPlaneServiceEventKind::PeerConnectFailed;
                            converted.retryable = event.retryable;
                            break;
                    }
                    const auto bytes = event_bytes(converted);
                    if (bytes > std::numeric_limits<std::size_t>::max() - batch_bytes) {
                        worker_failed = true;
                        break;
                    }
                    batch_bytes += bytes;
                    converted_batch.push_back(std::move(converted));
                }
                std::lock_guard lock(mutex_);
                if (converted_batch.size() != batch.size() ||
                    converted_batch.size() > service_limits_.event_capacity - events_.size() ||
                    batch_bytes > service_limits_.max_event_bytes - pending_event_bytes_) {
                    worker_failed = true;
                } else {
                    pending_event_bytes_ += batch_bytes;
                    for (auto& event : converted_batch)
                        events_.push_back(std::move(event));
                    event_queue_high_watermark_ = std::max(
                        event_queue_high_watermark_, events_.size());
                    event_bytes_high_watermark_ = std::max(
                        event_bytes_high_watermark_, pending_event_bytes_);
                }
            }
        }
    } catch (...) {
        worker_failed = true;
    }

    pending_tls_retirements_.clear();
    pending_inbound_tls_retirements_.clear();
    inbound_sessions_.clear();
    try {
        control_plane_->close();
    } catch (...) {
        worker_failed = true;
    }
    desired_peers_.clear();
    desired_peer_bytes_ = 0;
    desired_sessions_.clear();
    authenticated_sessions_.clear();
    retiring_sessions_.clear();
    peer_diagnostics_.clear();
    heartbeat_monitor.clear();
    reconnect_policy_.clear();

    {
        std::lock_guard lock(mutex_);
        published_desired_peers_ = 0;
        published_active_desired_peers_ = 0;
        published_reconnect_attempts_ = reconnect_attempts;
        published_successful_reauthentications_ = successful_reauthentications;
        published_heartbeat_timeouts_ = heartbeat_timeouts;
        published_scheduled_retries_ = 0;
        published_exhausted_retry_peers_ = 0;
        published_peer_health_.clear();
        published_authenticated_peers_.clear();
        stopped_at_ = std::chrono::steady_clock::now();
        if (worker_failed)
            worker_failure_message_ =
                "control-plane I/O worker stopped after an internal exception";
        if (worker_failed && events_.size() < service_limits_.event_capacity) {
            ControlPlaneServiceEvent failure;
            failure.kind = ControlPlaneServiceEventKind::WorkerFailed;
            failure.message = worker_failure_message_;
            const auto bytes = event_bytes(failure);
            if (bytes <= service_limits_.max_event_bytes - pending_event_bytes_) {
                pending_event_bytes_ += bytes;
                events_.push_back(std::move(failure));
                event_queue_high_watermark_ = std::max(
                    event_queue_high_watermark_, events_.size());
                event_bytes_high_watermark_ = std::max(
                    event_bytes_high_watermark_, pending_event_bytes_);
            }
        }
        worker_exited_ = true;
    }
    wake_.notify_all();
}

} // namespace dwe::world
