#pragma once

#include "dwe/core/Crypto.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace dwe::core {

inline constexpr std::uint32_t kPacketMagic = 0x44574531; // "DWE1"
inline constexpr std::uint8_t kProtocolVersion = 3;
inline constexpr std::size_t kHeaderSize = 12;
inline constexpr std::size_t kMaxDatagramSize = 1200;
inline constexpr std::size_t kMaxPayloadSize = kMaxDatagramSize - kHeaderSize;
inline constexpr std::size_t kSessionIdSize = 8;
inline constexpr std::size_t kChannelHeaderSize = kSessionIdSize + 1;
inline constexpr std::size_t kChannelCount = 7;

// ---- DWEP v3 security constants
inline constexpr std::size_t kCookieSize = 16;
inline constexpr std::size_t kSessionKeySize = 32;
inline constexpr std::size_t kPacketNumberSize = 8;
inline constexpr std::size_t kTagSize = 8;
// Every session-phase packet ends with packet_number (8) + tag (8).
inline constexpr std::size_t kTrailerSize = kPacketNumberSize + kTagSize;
// Hello is padded to at least this many payload bytes so that no reply to an unauthenticated
// sender is larger than the request that triggered it (anti-amplification).
inline constexpr std::size_t kMinHelloPayload = 64;
inline constexpr std::size_t kMaxChannelDataSize = kMaxPayloadSize - kTrailerSize - (kSessionIdSize + 1);
inline constexpr std::size_t kClientNonceSize = 8;
inline constexpr std::size_t kDisconnectPayloadSize = kSessionIdSize + 1;
// Ack payload = session_id (8) + entry count (1) + count * entry (channel 1, next_expected 4, bits 8).
inline constexpr std::size_t kAckHeaderSize = kSessionIdSize + 1;
inline constexpr std::size_t kAckEntrySize = 13;
inline constexpr std::size_t kMaxCredentialsSize = kMaxPayloadSize - (8 + 1 + kCookieSize + 2);
inline constexpr std::size_t kChallengePayloadSize = 8 + kCookieSize;
inline constexpr std::size_t kWelcomePayloadSize = 8 + 8 + kSessionKeySize + 8;
inline constexpr std::size_t kRejectPayloadSize = 8 + 1;

enum class MessageType : std::uint8_t {
    Ping = 1,          // Session keep-alive / RTT probe (payload: session ID)            [authenticated]
    Echo = 2,          // Reply to Ping (same payload and sequence)                       [authenticated]
    Error = 3,         // Reserved diagnostic text; the server no longer sends it; never answered
    Hello = 4,         // Client -> server: nonce, optional cookie, optional credentials, padded
    Welcome = 5,       // Server -> client: nonce echo, session ID, session key, player ID
    Disconnect = 6,    // Either direction: session ID + reason                           [authenticated]
    ChannelData = 7,   // Session-scoped application data; sequence = per-channel sequence [authenticated]
    Ack = 8,           // Acknowledgement of reliable channel messages                    [authenticated]
    DisconnectAck = 9, // Reply to Disconnect; never answered                             [authenticated]
    Challenge = 10,    // Server -> client: nonce echo + stateless address-validation cookie
    Reject = 11        // Server -> client: handshake refused (nonce echo + reason)
};

// Message types whose payload ends with the authentication trailer (packet number + tag).
bool carries_trailer(MessageType type);

enum class RejectReason : std::uint8_t {
    ServerFull = 0,
    AuthenticationFailed = 1,
    AuthenticationUnavailable = 2, // the login backend did not answer in time
    AlreadyLoggedIn = 3            // the player has a session and the server refuses a second one
};

enum class DisconnectReason : std::uint8_t {
    Requested = 0,       // Peer asked to leave
    Timeout = 1,         // Peer unresponsive or session idle
    ServerShutdown = 2,
    Replaced = 3         // The same player logged in again elsewhere
};

enum class ChannelId : std::uint8_t {
    Control = 0,
    Input = 1,
    Snapshot = 2,
    Combat = 3,
    Inventory = 4,
    Destruction = 5,
    WorldSync = 6
};

// How a logical channel delivers messages. The mapping is a protocol constant (see channel_delivery()).
enum class ChannelDelivery : std::uint8_t {
    Unreliable = 0,          // duplicates and too-old datagrams are dropped; arrival order, no retransmission
    UnreliableSequenced = 1, // only messages newer than the newest delivered one are delivered; no retransmission
    ReliableOrdered = 2      // acknowledged, retransmitted, delivered exactly once and in order
};

using SessionId = std::uint64_t;

struct Packet {
    std::uint8_t version{kProtocolVersion};
    MessageType type{MessageType::Ping};
    std::uint32_t sequence{0};
    std::vector<std::uint8_t> payload;
};

struct ChannelMessage {
    SessionId session_id{0};
    ChannelId channel{ChannelId::Control};
    std::vector<std::uint8_t> data;
};

bool serialize(const Packet& packet, std::vector<std::uint8_t>& output, std::string* error = nullptr);
bool deserialize(std::span<const std::uint8_t> bytes, Packet& output, std::string* error = nullptr);

// Disconnect payload = session_id (8 bytes) + reason (1 byte).
struct DisconnectMessage {
    SessionId session_id{0};
    DisconnectReason reason{DisconnectReason::Requested};
};
bool encode_disconnect_payload(const DisconnectMessage& message, std::vector<std::uint8_t>& output,
                               std::string* error = nullptr);
bool decode_disconnect_payload(std::span<const std::uint8_t> bytes, DisconnectMessage& message,
                               std::string* error = nullptr);

// Handshake messages (not authenticated by a session key; protected by the nonce echo and the cookie).
//
// Hello payload = nonce (8, non-zero) | cookie_len (1: 0 or 16) | cookie | credentials_len (2) |
// credentials | zero padding up to kMinHelloPayload bytes. The first Hello carries no cookie; the
// second carries the cookie from the Challenge. A repeated Hello with the same nonce is a
// retransmission; a different nonce from the same endpoint is a new client incarnation.
struct HelloMessage {
    std::uint64_t nonce{0};
    std::vector<std::uint8_t> cookie;       // empty or kCookieSize bytes
    std::vector<std::uint8_t> credentials;  // opaque to the protocol; at most kMaxCredentialsSize
};
bool encode_hello_payload(const HelloMessage& message, std::vector<std::uint8_t>& output, std::string* error = nullptr);
bool decode_hello_payload(std::span<const std::uint8_t> bytes, HelloMessage& message, std::string* error = nullptr);

// Challenge payload = nonce echo (8) | cookie (16).
struct ChallengeMessage {
    std::uint64_t nonce{0};
    std::array<std::uint8_t, kCookieSize> cookie{};
};
bool encode_challenge_payload(const ChallengeMessage& message, std::vector<std::uint8_t>& output, std::string* error = nullptr);
bool decode_challenge_payload(std::span<const std::uint8_t> bytes, ChallengeMessage& message, std::string* error = nullptr);

// Welcome payload = nonce echo (8) | session ID (8) | session key (32) | player ID (8, 0 = anonymous).
struct WelcomeMessage {
    std::uint64_t nonce{0};
    SessionId session_id{0};
    std::array<std::uint8_t, kSessionKeySize> session_key{};
    std::uint64_t player_id{0};
};
bool encode_welcome_payload(const WelcomeMessage& message, std::vector<std::uint8_t>& output, std::string* error = nullptr);
bool decode_welcome_payload(std::span<const std::uint8_t> bytes, WelcomeMessage& message, std::string* error = nullptr);

// Reject payload = nonce echo (8) | reason (1).
struct RejectMessage {
    std::uint64_t nonce{0};
    RejectReason reason{RejectReason::ServerFull};
};
bool encode_reject_payload(const RejectMessage& message, std::vector<std::uint8_t>& output, std::string* error = nullptr);
bool decode_reject_payload(std::span<const std::uint8_t> bytes, RejectMessage& message, std::string* error = nullptr);

// ---- Per-packet authentication (session phase) ---------------------------------------------------
//
// seal_packet appends packet_number (8, big-endian) and an 8-byte tag
//   tag = HMAC-SHA-256(direction key, version | type | sequence | packet_number | payload)[0..8]
// to the payload. open_packet checks the tag in constant time and strips the trailer; it does NOT
// check the packet number for replays (the caller does, after the tag has been verified).
void seal_packet(Packet& packet, const HmacSha256& key, std::uint64_t packet_number);
bool open_packet(Packet& packet, const HmacSha256& key, std::uint64_t& packet_number);

// One key per direction, derived from the session key, so a packet cannot be reflected back to its sender.
struct SessionKeys {
    HmacSha256 send;
    HmacSha256 receive;
};
SessionKeys derive_session_keys(std::span<const std::uint8_t> session_key, bool is_client);

// One acknowledgement per reliable channel. next_expected acknowledges every message with a
// smaller sequence (serial arithmetic); bit i of received_bits acknowledges next_expected + 1 + i.
struct AckEntry {
    ChannelId channel{ChannelId::Control};
    std::uint32_t next_expected{0};
    std::uint64_t received_bits{0};
};
struct AckMessage {
    SessionId session_id{0};
    std::vector<AckEntry> entries;
};
bool encode_ack_payload(const AckMessage& message, std::vector<std::uint8_t>& output,
                        std::string* error = nullptr);
bool decode_ack_payload(std::span<const std::uint8_t> bytes, AckMessage& message,
                        std::string* error = nullptr);

// Session IDs are encoded as unsigned 64-bit big-endian values.
bool encode_session_id(SessionId session_id, std::vector<std::uint8_t>& output,
                       std::string* error = nullptr);
bool decode_session_id(std::span<const std::uint8_t> bytes, SessionId& session_id,
                       std::string* error = nullptr);

// Channel payload = session_id (8 bytes) + channel_id (1 byte) + application data.
bool encode_channel_payload(const ChannelMessage& message, std::vector<std::uint8_t>& output,
                            std::string* error = nullptr);
bool decode_channel_payload(std::span<const std::uint8_t> bytes, ChannelMessage& message,
                            std::string* error = nullptr);
const char* channel_name(ChannelId channel);

// Delivery guarantee of each logical channel. Fixed by the protocol so both peers agree.
//   Control, Combat, Inventory, Destruction, WorldSync -> ReliableOrdered
//   Input                                              -> Unreliable (every distinct message counts;
//                                                         duplicates and too-old ones are dropped)
//   Snapshot                                           -> UnreliableSequenced (only the newest counts)
ChannelDelivery channel_delivery(ChannelId channel);
const char* delivery_name(ChannelDelivery delivery);
inline bool is_reliable(ChannelId channel) {
    return channel_delivery(channel) == ChannelDelivery::ReliableOrdered;
}
bool is_known_channel_id(std::uint8_t raw);

} // namespace dwe::core
