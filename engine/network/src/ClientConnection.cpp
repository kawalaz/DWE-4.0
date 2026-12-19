#include "dwe/network/ClientConnection.h"

#include <utility>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace dwe::network {

using namespace dwe::core;

const char* client_state_name(ClientState state) {
    switch (state) {
        case ClientState::Idle: return "Idle";
        case ClientState::Connecting: return "Connecting";
        case ClientState::Connected: return "Connected";
        case ClientState::Disconnecting: return "Disconnecting";
        case ClientState::Closed: return "Closed";
        case ClientState::Failed: return "Failed";
    }
    return "Unknown";
}

ClientConnection::ClientConnection(ITransport& transport, ClientConfig config, ClockFn clock)
    : transport_(transport), config_(std::move(config)),
      clock_(clock ? std::move(clock) : ClockFn([] { return Clock::now(); })),
      channels_(1, config_.channel) {
    nonce_ = config_.nonce;
    if (nonce_ == 0) {
        std::uint8_t bytes[8];
        const RandomFn rng = config_.random ? config_.random : default_random();
        if (!rng(bytes, sizeof(bytes))) {
            random_failed_ = true;  // connect() will report it; never fall back to a guessable nonce
        } else {
            for (const auto b : bytes) nonce_ = (nonce_ << 8) | b;
            if (nonce_ == 0) nonce_ = 1;
        }
    }
}

void ClientConnection::fail(std::string reason) {
    state_ = ClientState::Failed;
    failure_reason_ = std::move(reason);
}

void ClientConnection::send_packet(const Packet& original, TimePoint now) {
    const Packet* to_send = &original;
    Packet sealed;
    if (carries_trailer(original.type)) {
        if (!keys_ready_) return;  // a session-phase packet before the keys exist cannot be authenticated
        sealed = original;
        seal_packet(sealed, keys_.send, send_packet_number_++);
        to_send = &sealed;
    }
    const Packet& packet = *to_send;
    if (!serialize(packet, tx_buffer_)) return;
    // Before the handshake completes we talk to the configured host; afterwards to the pinned endpoint.
    const bool ok = pinned_ ? transport_.send_to(pinned_address_, pinned_port_, tx_buffer_)
                            : transport_.send_to(config_.host, config_.port, tx_buffer_);
    if (ok) {
        ++stats_.packets_sent;
        last_sent_ = now;
    }
}

void ClientConnection::send_hello(TimePoint now) {
    Packet hello;
    hello.type = MessageType::Hello;
    hello.sequence = hello_sequence_;
    HelloMessage message;
    message.nonce = nonce_;
    if (!cookie_.empty()) {
        // Second step of the handshake: the address is proven, so credentials may follow.
        message.cookie = cookie_;
        message.credentials = config_.credentials;
    }
    if (!encode_hello_payload(message, hello.payload)) {
        fail("credentials are too large for one Hello");
        return;
    }
    send_packet(hello, now);
    ++stats_.hellos_sent;
}

void ClientConnection::send_disconnect(TimePoint now) {
    Packet bye;
    bye.type = MessageType::Disconnect;
    bye.sequence = 1;
    encode_disconnect_payload(DisconnectMessage{session_id_, DisconnectReason::Requested}, bye.payload);
    send_packet(bye, now);
}

void ClientConnection::connect() {
    if (state_ != ClientState::Idle && state_ != ClientState::Closed && state_ != ClientState::Failed) return;
    if (random_failed_) {
        fail("no secure random source available");
        return;
    }
    const TimePoint now = clock_();
    state_ = ClientState::Connecting;
    failure_reason_.clear();
    server_closed_ = false;
    pinned_ = false;
    session_id_ = 0;
    player_id_ = 0;
    cookie_.clear();
    keys_ready_ = false;
    send_packet_number_ = 1;
    replay_ = ReplayWindow{};
    connect_started_ = last_received_ = now;
    hello_backoff_ = config_.hello_interval;
    next_hello_at_ = now + hello_backoff_;
    send_hello(now);
}

SendStatus ClientConnection::send(ChannelId channel, std::span<const std::uint8_t> data) {
    if (state_ != ClientState::Connected) return SendStatus::Failed;
    return channels_.send(channel, data, clock_());
}

void ClientConnection::disconnect() {
    if (state_ == ClientState::Connecting || state_ == ClientState::Idle) {
        state_ = ClientState::Closed;
        return;
    }
    if (state_ != ClientState::Connected) return;
    const TimePoint now = clock_();
    state_ = ClientState::Disconnecting;
    disconnect_started_ = now;
    next_disconnect_at_ = now + std::chrono::milliseconds(250);
    send_disconnect(now);
}

void ClientConnection::flush_channels(TimePoint now) {
    channels_.update(now);
    std::vector<Packet> packets;
    channels_.drain_outgoing(packets);
    for (const auto& p : packets) send_packet(p, now);
}

void ClientConnection::handle_datagram(const TransportDatagram& datagram, TimePoint now) {
    // Only the server we are talking to may influence this session. Session IDs are small
    // sequential numbers and therefore guessable, so the source address is part of the check.
    if (pinned_) {
        if (datagram.address != pinned_address_ || datagram.port != pinned_port_) {
            ++stats_.foreign_source_dropped;
            return;
        }
    } else if (datagram.port != config_.port) {
        ++stats_.foreign_source_dropped;
        return;
    }

    Packet packet;
    if (!deserialize(datagram.bytes, packet)) {
        ++stats_.malformed;
        return;
    }
    ++stats_.packets_received;

    if (state_ == ClientState::Connecting) {
        // Handshake replies are authenticated by the echo of our own random nonce: a party that cannot
        // see our Hello (an off-path attacker spoofing the server's address) cannot guess it.
        const auto pin = [&] {
            if (pinned_) return;
            pinned_address_ = datagram.address;
            pinned_port_ = datagram.port;
            pinned_ = true;
        };
        if (packet.type == MessageType::Challenge) {
            ChallengeMessage challenge;
            if (!decode_challenge_payload(packet.payload, challenge) || challenge.nonce != nonce_) return;
            pin();
            ++stats_.challenges_received;
            cookie_.assign(challenge.cookie.begin(), challenge.cookie.end());
            send_hello(now);  // answer at once with the cookie and the credentials
        } else if (packet.type == MessageType::Welcome) {
            WelcomeMessage welcome;
            if (!decode_welcome_payload(packet.payload, welcome) || welcome.nonce != nonce_) return;
            pin();
            session_id_ = welcome.session_id;
            player_id_ = welcome.player_id;
            keys_ = derive_session_keys(welcome.session_key, /*is_client=*/true);
            secure_zero(welcome.session_key.data(), welcome.session_key.size());
            keys_ready_ = true;
            send_packet_number_ = 1;
            replay_ = ReplayWindow{};
            // The login is done: the credentials (a single-use token) have no further use and must not linger.
            secure_zero(config_.credentials.data(), config_.credentials.size());
            config_.credentials.clear();
            cookie_.clear();
            channels_ = ChannelManager(welcome.session_id, config_.channel);
            state_ = ClientState::Connected;
            last_received_ = last_sent_ = now;
            stats_.handshake_latency = now - connect_started_;
        } else if (packet.type == MessageType::Reject) {
            RejectMessage reject;
            if (!decode_reject_payload(packet.payload, reject) || reject.nonce != nonce_) return;
            switch (reject.reason) {
                case RejectReason::ServerFull: fail("server is full"); break;
                case RejectReason::AuthenticationFailed: fail("authentication failed"); break;
                case RejectReason::AuthenticationUnavailable: fail("authentication service unavailable"); break;
                case RejectReason::AlreadyLoggedIn: fail("player is already logged in"); break;
            }
        } else if (packet.type == MessageType::Error) {
            ++stats_.errors_received;
        }
        return;
    }

    // Session phase: every packet that carries the trailer must verify, and must not be a replay.
    if ((state_ == ClientState::Connected || state_ == ClientState::Disconnecting) && carries_trailer(packet.type)) {
        std::uint64_t packet_number = 0;
        if (!keys_ready_ || !open_packet(packet, keys_.receive, packet_number)) {
            ++stats_.tag_failures;
            return;
        }
        if (replay_.check_and_mark(packet_number) != ReplayWindow::Result::Accepted) {
            ++stats_.replays_dropped;
            return;
        }
        channels_.note_peer_activity(now);  // verified, fresh packet from the server
    }

    if (state_ == ClientState::Disconnecting) {
        SessionId id = 0;
        if (packet.type == MessageType::DisconnectAck && decode_session_id(packet.payload, id) && id == session_id_) {
            state_ = ClientState::Closed;
        }
        return;
    }
    if (state_ != ClientState::Connected) return;

    switch (packet.type) {
        case MessageType::ChannelData: {
            ChannelMessage message;
            if (!decode_channel_payload(packet.payload, message) || message.session_id != session_id_) return;
            last_received_ = now;
            channels_.on_channel_data(message.channel, packet.sequence, message.data, now);
            break;
        }
        case MessageType::Ack: {
            AckMessage ack;
            if (!decode_ack_payload(packet.payload, ack) || ack.session_id != session_id_) return;
            last_received_ = now;
            channels_.on_ack(ack, now);
            break;
        }
        case MessageType::Echo: {
            SessionId id = 0;
            if (!decode_session_id(packet.payload, id) || id != session_id_) return;
            last_received_ = now;
            ++stats_.echoes_received;
            const auto it = pending_pings_.find(packet.sequence);
            if (it != pending_pings_.end()) {
                channels_.add_rtt_sample(now - it->second);
                pending_pings_.erase(it);
            }
            break;
        }
        case MessageType::Disconnect: {
            DisconnectMessage message;
            if (!decode_disconnect_payload(packet.payload, message) || message.session_id != session_id_) return;
            server_closed_ = true;
            state_ = ClientState::Closed;
            switch (message.reason) {
                case DisconnectReason::ServerShutdown: failure_reason_ = "server shut down"; break;
                case DisconnectReason::Timeout: failure_reason_ = "server closed the session (timeout)"; break;
                case DisconnectReason::Replaced: failure_reason_ = "logged in from another location"; break;
                case DisconnectReason::Requested: failure_reason_ = "server closed the session"; break;
            }
            break;
        }
        case MessageType::Error:
            ++stats_.errors_received;
            break;
        default:
            break;  // Welcome retransmissions, DisconnectAck, anything a client does not expect
    }
}

void ClientConnection::update() {
    if (state_ == ClientState::Idle || finished()) return;
    TimePoint now = clock_();

    for (int i = 0; i < 1024; ++i) {
        TransportDatagram datagram;
        std::string error;
        if (!transport_.receive(datagram, 0, &error)) {
            if (error.empty()) break;
            continue;  // a datagram was dropped by the transport (e.g. oversized): keep draining
        }
        now = clock_();
        handle_datagram(datagram, now);
        if (finished()) return;
    }
    now = clock_();

    switch (state_) {
        case ClientState::Connecting:
            if (now - connect_started_ >= config_.connect_timeout) {
                fail("handshake timed out");
            } else if (now >= next_hello_at_) {
                send_hello(now);
                hello_backoff_ = std::min(hello_backoff_ * 2, std::chrono::milliseconds(1000));
                next_hello_at_ = now + hello_backoff_;
            }
            break;

        case ClientState::Connected:
            flush_channels(now);
            if (channels_.failed()) {
                fail("reliable delivery to the server failed (no acknowledgement)");
                break;
            }
            if (now - last_received_ >= config_.server_timeout) {
                fail("no packets from the server (server timeout)");
                break;
            }
            if (now - last_sent_ >= config_.keepalive_interval) {
                Packet ping;
                ping.type = MessageType::Ping;
                ping.sequence = ++ping_sequence_;
                encode_session_id(session_id_, ping.payload);
                if (pending_pings_.size() >= 8) pending_pings_.clear();  // bounded: unanswered probes are forgotten
                pending_pings_[ping.sequence] = now;
                send_packet(ping, now);
                ++stats_.pings_sent;
            }
            break;

        case ClientState::Disconnecting:
            if (now - disconnect_started_ >= config_.disconnect_timeout) {
                state_ = ClientState::Closed;  // the server will expire the session on its own
            } else if (now >= next_disconnect_at_) {
                send_disconnect(now);
                next_disconnect_at_ = now + std::chrono::milliseconds(250);
            }
            break;

        default:
            break;
    }
}

} // namespace dwe::network
