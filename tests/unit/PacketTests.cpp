#include "dwe/core/Packet.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>
#include <cstddef>
#include <cstdint>

namespace {
int failures = 0;
void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}
}

int main() {
    using namespace dwe::core;
    Packet source;
    source.type = MessageType::Echo;
    source.sequence = 0x12345678;
    source.payload = {'D', 'W', 'E'};
    std::vector<std::uint8_t> bytes;
    std::string error;
    check(serialize(source, bytes, &error), "serialize valid packet");

    Packet decoded;
    check(deserialize(bytes, decoded, &error), "deserialize valid packet");
    check(decoded.sequence == source.sequence, "sequence round trip");
    check(decoded.type == source.type, "type round trip");
    check(decoded.payload == source.payload, "payload round trip");

    // Exact wire layout (big endian), as documented in docs/protocols/dwep-v1.md.
    const std::vector<std::uint8_t> expected_wire = {
        'D', 'W', 'E', '1',      // magic
        3,                       // version (DWEP v3)
        2,                       // type: Echo
        0x12, 0x34, 0x56, 0x78,  // sequence
        0x00, 0x03,              // payload length
        'D', 'W', 'E'};          // payload
    check(bytes == expected_wire, "wire layout matches DWEP v3");

    auto malformed = bytes;
    malformed[0] = 0;
    check(!deserialize(malformed, decoded, &error), "reject invalid magic");

    Packet too_large;
    too_large.payload.resize(kMaxPayloadSize + 1);
    check(!serialize(too_large, bytes, &error), "reject oversized payload");
    bytes = expected_wire;

    // Boundaries.
    Packet empty;
    std::vector<std::uint8_t> empty_bytes;
    check(serialize(empty, empty_bytes, &error), "serialize empty payload");
    check(empty_bytes.size() == kHeaderSize, "empty packet is exactly the header");
    check(deserialize(empty_bytes, decoded, &error) && decoded.payload.empty(), "empty payload round trip");

    Packet largest;
    largest.payload.assign(kMaxPayloadSize, 0xAB);
    std::vector<std::uint8_t> largest_bytes;
    check(serialize(largest, largest_bytes, &error), "serialize max payload");
    check(largest_bytes.size() == kMaxDatagramSize, "max packet is exactly kMaxDatagramSize");
    check(deserialize(largest_bytes, decoded, &error) && decoded.payload == largest.payload,
          "max payload round trip");

    // Datagram one byte over the limit, even with an internally consistent header.
    auto over_limit = largest_bytes;
    over_limit.push_back(0);
    over_limit[10] = static_cast<std::uint8_t>((kMaxPayloadSize + 1) >> 8);
    over_limit[11] = static_cast<std::uint8_t>((kMaxPayloadSize + 1) & 0xff);
    check(!deserialize(over_limit, decoded, &error), "reject datagram larger than kMaxDatagramSize");

    // Malformed input.
    check(!deserialize(std::vector<std::uint8_t>{}, decoded, &error), "reject empty input");
    check(!deserialize(std::vector<std::uint8_t>(bytes.begin(), bytes.begin() + 11), decoded, &error),
          "reject input shorter than header");

    auto bad_version = bytes;
    bad_version[4] = 1;  // v1 and v2 peers are rejected, not silently misparsed
    check(!deserialize(bad_version, decoded, &error), "reject unsupported version 1");
    bad_version[4] = 2;
    check(!deserialize(bad_version, decoded, &error), "reject unsupported version 2");

    for (const std::uint8_t bad_type : {std::uint8_t{0}, std::uint8_t{12}, std::uint8_t{255}}) {
        auto bad = bytes;
        bad[5] = bad_type;
        check(!deserialize(bad, decoded, &error), "reject unknown message type on decode");
    }

    auto len_too_big = bytes;
    len_too_big[11] = 4;  // declares 4 payload bytes, only 3 present
    check(!deserialize(len_too_big, decoded, &error), "reject declared length > actual");

    auto trailing = bytes;
    trailing.push_back('X');  // 4 payload bytes present, only 3 declared
    check(!deserialize(trailing, decoded, &error), "reject declared length < actual (trailing bytes)");

    // serialize() must be symmetric with deserialize().
    Packet bad_type_packet;
    bad_type_packet.type = static_cast<MessageType>(99);
    check(!serialize(bad_type_packet, empty_bytes, &error), "reject unknown message type on encode");
    Packet bad_version_packet;
    bad_version_packet.version = 1;
    check(!serialize(bad_version_packet, empty_bytes, &error), "reject unsupported version on encode");

    ChannelMessage channel;
    channel.session_id = 0x0102030405060708ULL;
    channel.channel = ChannelId::Combat;
    channel.data = {0xAA, 0xBB, 0xCC};
    std::vector<std::uint8_t> channel_bytes;
    check(encode_channel_payload(channel, channel_bytes, &error), "encode channel payload");
    check(channel_bytes.size() == kChannelHeaderSize + channel.data.size(), "channel payload includes 9-byte envelope");
    check(channel_bytes[0] == 1 && channel_bytes[7] == 8, "session ID uses big-endian encoding");
    ChannelMessage channel_decoded;
    check(decode_channel_payload(channel_bytes, channel_decoded, &error), "decode channel payload");
    check(channel_decoded.session_id == channel.session_id && channel_decoded.channel == channel.channel &&
          channel_decoded.data == channel.data, "channel payload round trip");
    auto bad_channel = channel_bytes;
    bad_channel[8] = 99;
    check(!decode_channel_payload(bad_channel, channel_decoded, &error), "reject unknown channel ID");
    check(!encode_session_id(0, channel_bytes, &error), "reject zero session ID");


    // ---- DWEP v2 additions -------------------------------------------------------------------
    for (const auto type : {MessageType::Ack, MessageType::DisconnectAck, MessageType::Challenge, MessageType::Reject}) {
        Packet p;
        p.type = type;
        std::vector<std::uint8_t> wire;
        check(serialize(p, wire, &error) && deserialize(wire, decoded, &error) && decoded.type == type,
              "Ack/DisconnectAck message types round trip");
    }

    // Channel policy is a protocol constant.
    check(channel_delivery(ChannelId::Control) == ChannelDelivery::ReliableOrdered, "Control is reliable");
    check(channel_delivery(ChannelId::Combat) == ChannelDelivery::ReliableOrdered, "Combat is reliable");
    check(channel_delivery(ChannelId::Inventory) == ChannelDelivery::ReliableOrdered, "Inventory is reliable");
    check(channel_delivery(ChannelId::Destruction) == ChannelDelivery::ReliableOrdered, "Destruction is reliable");
    check(channel_delivery(ChannelId::WorldSync) == ChannelDelivery::ReliableOrdered, "WorldSync is reliable");
    check(channel_delivery(ChannelId::Input) == ChannelDelivery::Unreliable, "Input is unreliable with duplicate detection");
    check(channel_delivery(ChannelId::Snapshot) == ChannelDelivery::UnreliableSequenced, "Snapshot is sequenced");
    check(kMaxChannelDataSize == kMaxDatagramSize - kHeaderSize - kTrailerSize - kChannelHeaderSize && kMaxChannelDataSize == 1163, "channel data limit leaves room for the 16-byte authentication trailer");

    // Ack codec.
    AckMessage ack;
    ack.session_id = 0x1122334455667788ULL;
    ack.entries = {{ChannelId::Control, 0x0A0B0C0D, 0x0102030405060708ULL},
                   {ChannelId::Combat, 7, 0}};
    std::vector<std::uint8_t> ack_bytes;
    check(encode_ack_payload(ack, ack_bytes, &error), "encode ack");
    check(ack_bytes.size() == kAckHeaderSize + 2 * kAckEntrySize, "ack size");
    const std::vector<std::uint8_t> ack_prefix = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 2,
                                                  0, 0x0A, 0x0B, 0x0C, 0x0D,
                                                  1, 2, 3, 4, 5, 6, 7, 8};
    check(std::vector<std::uint8_t>(ack_bytes.begin(), ack_bytes.begin() + 22) == ack_prefix,
          "ack wire layout is big-endian");
    AckMessage ack_decoded;
    check(decode_ack_payload(ack_bytes, ack_decoded, &error), "decode ack");
    check(ack_decoded.session_id == ack.session_id && ack_decoded.entries.size() == 2 &&
              ack_decoded.entries[0].next_expected == 0x0A0B0C0D &&
              ack_decoded.entries[0].received_bits == 0x0102030405060708ULL &&
              ack_decoded.entries[1].channel == ChannelId::Combat,
          "ack round trip");

    auto bad_ack = ack_bytes;
    bad_ack.pop_back();
    check(!decode_ack_payload(bad_ack, ack_decoded, &error), "reject ack with truncated entry");
    bad_ack = ack_bytes;
    bad_ack.push_back(0);
    check(!decode_ack_payload(bad_ack, ack_decoded, &error), "reject ack with trailing bytes");
    bad_ack = ack_bytes;
    bad_ack[8] = 0;
    check(!decode_ack_payload(bad_ack, ack_decoded, &error), "reject ack with zero entries");
    bad_ack[8] = 8;
    check(!decode_ack_payload(bad_ack, ack_decoded, &error), "reject ack with too many entries");
    bad_ack = ack_bytes;
    bad_ack[9] = static_cast<std::uint8_t>(ChannelId::Input);
    check(!decode_ack_payload(bad_ack, ack_decoded, &error), "reject ack for an unreliable channel");
    bad_ack = ack_bytes;
    bad_ack[9] = 99;
    check(!decode_ack_payload(bad_ack, ack_decoded, &error), "reject ack for an unknown channel");
    bad_ack = ack_bytes;
    bad_ack[9 + kAckEntrySize] = bad_ack[9];  // second entry repeats the first channel
    check(!decode_ack_payload(bad_ack, ack_decoded, &error), "reject duplicate channel in ack");
    bad_ack = ack_bytes;
    for (int i = 0; i < 8; ++i) bad_ack[static_cast<std::size_t>(i)] = 0;
    check(!decode_ack_payload(bad_ack, ack_decoded, &error), "reject ack with zero session ID");
    check(!decode_ack_payload(std::vector<std::uint8_t>(5, 1), ack_decoded, &error), "reject short ack");
    AckMessage empty_ack;
    empty_ack.session_id = 1;
    check(!encode_ack_payload(empty_ack, ack_bytes, &error), "reject encoding an empty ack");
    AckMessage unreliable_ack;
    unreliable_ack.session_id = 1;
    unreliable_ack.entries = {{ChannelId::Snapshot, 1, 0}};
    check(!encode_ack_payload(unreliable_ack, ack_bytes, &error), "reject encoding an ack for an unreliable channel");

    // Disconnect and Hello codecs.
    DisconnectMessage bye{42, DisconnectReason::Timeout};
    std::vector<std::uint8_t> bye_bytes;
    check(encode_disconnect_payload(bye, bye_bytes, &error) && bye_bytes.size() == kDisconnectPayloadSize,
          "encode disconnect");
    DisconnectMessage bye_decoded;
    check(decode_disconnect_payload(bye_bytes, bye_decoded, &error) && bye_decoded.session_id == 42 &&
              bye_decoded.reason == DisconnectReason::Timeout,
          "disconnect round trip");
    bye_bytes[8] = 77;
    check(!decode_disconnect_payload(bye_bytes, bye_decoded, &error), "reject unknown disconnect reason");
    check(!decode_disconnect_payload(std::vector<std::uint8_t>(8, 1), bye_decoded, &error),
          "reject disconnect without reason byte");
    check(!encode_disconnect_payload(DisconnectMessage{0, DisconnectReason::Requested}, bye_bytes, &error),
          "reject disconnect with zero session ID");

    check(decode_disconnect_payload(std::vector<std::uint8_t>{0, 0, 0, 0, 0, 0, 0, 5, 3}, bye_decoded, &error) &&
              bye_decoded.reason == DisconnectReason::Replaced, "Replaced is a valid disconnect reason");

    // ---- DWEP v3 handshake messages ---------------------------------------------------------------
    {
        HelloMessage hello;
        hello.nonce = 0xDEADBEEF12345678ULL;
        std::vector<std::uint8_t> bytes3;
        check(encode_hello_payload(hello, bytes3, &error), "encode a first Hello (no cookie, no credentials)");
        check(bytes3.size() == kMinHelloPayload, "Hello is padded to the minimum size (anti-amplification)");
        HelloMessage back;
        check(decode_hello_payload(bytes3, back, &error) && back.nonce == hello.nonce && back.cookie.empty() && back.credentials.empty(), "first Hello round trip");

        hello.cookie.assign(kCookieSize, 0xAB);
        hello.credentials = {1, 2, 3, 4, 5};
        check(encode_hello_payload(hello, bytes3, &error) && bytes3.size() == kMinHelloPayload, "Hello with cookie and credentials still fits the minimum");
        check(decode_hello_payload(bytes3, back, &error) && back.cookie == hello.cookie && back.credentials == hello.credentials, "second Hello round trip");
        hello.credentials.assign(kMaxCredentialsSize, 9);
        check(encode_hello_payload(hello, bytes3, &error) && bytes3.size() == kMaxPayloadSize, "the largest credentials fill the datagram exactly");
        check(decode_hello_payload(bytes3, back, &error) && back.credentials.size() == kMaxCredentialsSize, "largest credentials round trip");
        hello.credentials.assign(kMaxCredentialsSize + 1, 9);
        check(!encode_hello_payload(hello, bytes3, &error), "reject credentials larger than a datagram");
        hello.credentials.clear();
        hello.cookie.assign(5, 1);
        check(!encode_hello_payload(hello, bytes3, &error), "reject a cookie of the wrong size on encode");
        hello.cookie.clear();
        hello.nonce = 0;
        check(!encode_hello_payload(hello, bytes3, &error), "reject zero nonce on encode");

        hello.nonce = 7;
        encode_hello_payload(hello, bytes3, &error);
        check(!decode_hello_payload(std::vector<std::uint8_t>(bytes3.begin(), bytes3.begin() + 63), back, &error), "reject a Hello shorter than 64 bytes (no reply to tiny packets)");
        check(!decode_hello_payload(std::vector<std::uint8_t>{}, back, &error), "reject an empty Hello");
        auto bad_hello = bytes3;
        for (int i = 0; i < 8; ++i) bad_hello[static_cast<std::size_t>(i)] = 0;
        check(!decode_hello_payload(bad_hello, back, &error), "reject zero nonce on decode");
        bad_hello = bytes3;
        bad_hello[8] = 5;  // cookie length that is neither 0 nor 16
        check(!decode_hello_payload(bad_hello, back, &error), "reject a cookie length other than 0 or 16");
        bad_hello = bytes3;
        bad_hello[9] = 0xFF; bad_hello[10] = 0xFF;  // credentials length beyond the payload
        check(!decode_hello_payload(bad_hello, back, &error), "reject credentials length exceeding the payload");
        bad_hello = bytes3;
        bad_hello[60] = 1;  // junk in the padding
        check(!decode_hello_payload(bad_hello, back, &error), "reject non-zero padding");
        // cookie claims 16 bytes but the packet ends before it (cookie_len = 16 with only padding after)
        bad_hello = bytes3;
        bad_hello.resize(kMinHelloPayload);
        bad_hello[8] = 16;
        check(decode_hello_payload(bad_hello, back, &error) ? back.cookie.size() == kCookieSize : true, "a declared cookie is read from inside the payload");
    }
    {
        ChallengeMessage ch;
        ch.nonce = 42;
        for (std::size_t i = 0; i < kCookieSize; ++i) ch.cookie[i] = static_cast<std::uint8_t>(i + 1);
        std::vector<std::uint8_t> c;
        check(encode_challenge_payload(ch, c, &error) && c.size() == kChallengePayloadSize, "encode Challenge");
        ChallengeMessage back;
        check(decode_challenge_payload(c, back, &error) && back.nonce == 42 && back.cookie == ch.cookie, "Challenge round trip");
        check(kHeaderSize + kChallengePayloadSize < kHeaderSize + kMinHelloPayload, "a Challenge is smaller than the smallest Hello");
        c.push_back(0);
        check(!decode_challenge_payload(c, back, &error), "reject an oversized Challenge");
        c.resize(10);
        check(!decode_challenge_payload(c, back, &error), "reject a truncated Challenge");
        check(!encode_challenge_payload(ChallengeMessage{}, c, &error), "reject a Challenge with a zero nonce");
    }
    {
        WelcomeMessage w;
        w.nonce = 0x1111;
        w.session_id = 0x2222;
        for (std::size_t i = 0; i < kSessionKeySize; ++i) w.session_key[i] = static_cast<std::uint8_t>(0xF0 + i);
        w.player_id = 0x3333;
        std::vector<std::uint8_t> bytes4;
        check(encode_welcome_payload(w, bytes4, &error) && bytes4.size() == kWelcomePayloadSize, "encode Welcome");
        check(kHeaderSize + kWelcomePayloadSize <= kHeaderSize + kMinHelloPayload, "a Welcome is not larger than the smallest Hello");
        WelcomeMessage back;
        check(decode_welcome_payload(bytes4, back, &error) && back.nonce == 0x1111 && back.session_id == 0x2222 &&
                  back.session_key == w.session_key && back.player_id == 0x3333, "Welcome round trip");
        auto bad = bytes4; bad.pop_back();
        check(!decode_welcome_payload(bad, back, &error), "reject a truncated Welcome");
        bad = bytes4; for (int i = 0; i < 8; ++i) bad[static_cast<std::size_t>(8 + i)] = 0;
        check(!decode_welcome_payload(bad, back, &error), "reject a Welcome with session ID zero");
        w.session_id = 0;
        check(!encode_welcome_payload(w, bytes4, &error), "reject encoding session ID zero");
    }
    {
        RejectMessage r{99, RejectReason::AuthenticationFailed};
        std::vector<std::uint8_t> bytes5;
        check(encode_reject_payload(r, bytes5, &error) && bytes5.size() == kRejectPayloadSize, "encode Reject");
        RejectMessage back;
        check(decode_reject_payload(bytes5, back, &error) && back.nonce == 99 && back.reason == RejectReason::AuthenticationFailed, "Reject round trip");
        bytes5[8] = 9;
        check(!decode_reject_payload(bytes5, back, &error), "reject an unknown Reject reason");
        check(!decode_reject_payload(std::vector<std::uint8_t>(3, 1), back, &error), "reject a truncated Reject");
    }

    // ---- per-packet authentication ----------------------------------------------------------------
    {
        const auto keys_client = derive_session_keys(std::vector<std::uint8_t>(32, 0x5A), true);
        const auto keys_server = derive_session_keys(std::vector<std::uint8_t>(32, 0x5A), false);
        Packet original;
        original.type = MessageType::ChannelData;
        original.sequence = 0xCAFEBABE;
        encode_channel_payload(ChannelMessage{77, ChannelId::Combat, {1, 2, 3, 4, 5, 6, 7}}, original.payload);
        const auto inner = original.payload;

        Packet sealed = original;
        seal_packet(sealed, keys_client.send, 123456789);
        check(sealed.payload.size() == inner.size() + kTrailerSize, "sealing adds exactly the 16-byte trailer");
        std::vector<std::uint8_t> wire;
        check(serialize(sealed, wire, &error) && deserialize(wire, decoded, &error), "a sealed packet survives serialization");

        Packet received = decoded;
        std::uint64_t pn = 0;
        check(open_packet(received, keys_server.receive, pn) && pn == 123456789 && received.payload == inner,
              "the peer verifies the tag, recovers the packet number and the original payload");

        // reflection: the receiver's *send* key must not validate a packet it received
        received = decoded;
        check(!open_packet(received, keys_server.send, pn), "direction keys: a packet cannot be reflected back (wrong direction key)");
        // wrong session key
        received = decoded;
        const auto stranger = derive_session_keys(std::vector<std::uint8_t>(32, 0x5B), false);
        check(!open_packet(received, stranger.receive, pn), "a packet sealed with another session key is rejected");

        // every single bit of every header field and payload byte is authenticated
        int accepted_tampered = 0, total = 0;
        for (std::size_t byte = 0; byte < sealed.payload.size(); ++byte) {
            for (int bit = 0; bit < 8; ++bit) {
                Packet t = sealed;
                t.payload[byte] = static_cast<std::uint8_t>(t.payload[byte] ^ (1u << bit));
                ++total;
                accepted_tampered += open_packet(t, keys_server.receive, pn) ? 1 : 0;
            }
        }
        check(accepted_tampered == 0, "flipping any single bit of payload, packet number or tag is detected (" + std::to_string(total) + " variants)");
        Packet t = sealed; t.sequence ^= 1;
        check(!open_packet(t, keys_server.receive, pn), "the envelope sequence is authenticated");
        t = sealed; t.type = MessageType::Ack;
        check(!open_packet(t, keys_server.receive, pn), "the message type is authenticated");
        t = sealed; t.version = 2;
        check(!open_packet(t, keys_server.receive, pn), "the protocol version is authenticated");
        t = sealed; t.payload.pop_back();
        check(!open_packet(t, keys_server.receive, pn), "a truncated tag is rejected");
        t = sealed; t.payload.push_back(0);
        check(!open_packet(t, keys_server.receive, pn), "an extended payload is rejected");
        Packet tiny; tiny.type = MessageType::Ping; tiny.payload = {1, 2, 3};
        check(!open_packet(tiny, keys_server.receive, pn), "a payload shorter than the trailer is rejected");
        // the packet number is part of the tag: the same payload sealed with another number has another tag
        Packet other = original;
        seal_packet(other, keys_client.send, 123456790);
        check(other.payload != sealed.payload && !(std::equal(other.payload.end() - 8, other.payload.end(), sealed.payload.end() - 8)), "a different packet number gives a different tag");

        check(carries_trailer(MessageType::ChannelData) && carries_trailer(MessageType::Ack) && carries_trailer(MessageType::Ping) &&
                  carries_trailer(MessageType::Echo) && carries_trailer(MessageType::Disconnect) && carries_trailer(MessageType::DisconnectAck),
              "session-phase messages carry the trailer");
        check(!carries_trailer(MessageType::Hello) && !carries_trailer(MessageType::Challenge) && !carries_trailer(MessageType::Welcome) &&
                  !carries_trailer(MessageType::Reject) && !carries_trailer(MessageType::Error), "handshake messages do not");
    }

    check(failures == 0, "all tests pass");
    if (failures == 0) std::cout << "All DWE packet tests passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
