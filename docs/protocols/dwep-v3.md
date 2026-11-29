# DWEP v3

Wire protocol of DWE 0.4.0. All multi-byte integers are **big-endian**. v1 and v2 packets are rejected (there is no
version negotiation). The 12-byte envelope is unchanged except for the version byte.

## Envelope

| Field | Size |
|---|---:|
| Magic `DWE1` | 4 |
| Protocol version (**3**) | 1 |
| Message type | 1 |
| Sequence | 4 |
| Payload length | 2 |
| Payload | 0-1188 |

Total datagram 12-1200 bytes; declared payload length must match exactly; oversized datagrams are rejected whole.

## Message types

| # | Name | Direction | Authenticated trailer | Notes |
|--:|---|---|:---:|---|
| 1 | Ping | C->S | yes | payload: session ID. Keep-alive and RTT probe. |
| 2 | Echo | S->C | yes | same payload and sequence as the Ping |
| 3 | Error | - | no | reserved; the server no longer sends it |
| 4 | Hello | C->S | no | nonce, optional cookie, optional credentials, padded |
| 5 | Welcome | S->C | no | nonce echo, session ID, session key, player ID |
| 6 | Disconnect | either | yes | session ID + reason (0 Requested, 1 Timeout, 2 ServerShutdown, 3 Replaced) |
| 7 | ChannelData | either | yes | session ID + channel + data; sequence = per-channel message sequence |
| 8 | Ack | either | yes | as in v2 |
| 9 | DisconnectAck | S->C | yes | payload: session ID |
| 10 | Challenge | S->C | no | nonce echo + cookie |
| 11 | Reject | S->C | no | nonce echo + reason (0 ServerFull, 1 AuthenticationFailed, 2 AuthenticationUnavailable, 3 AlreadyLoggedIn) |

Reply-class messages (Echo, Error, Welcome, DisconnectAck, Challenge, Reject, Ack) are never answered.

## Handshake

```
client                                           server
  | Hello(nonce N)                    --------->  |  no state is created
  |  <---------  Challenge(N, cookie)             |  stateless; 36 bytes
  | Hello(N, cookie, credentials)     --------->  |  cookie checked, then login (maybe asynchronous)
  |  <---------  Welcome(N, session ID, key, player)  or  Reject(N, reason)
```
* **Hello payload** = `nonce (8, non-zero) | cookie_len (1: 0 or 16) | cookie | credentials_len (2) | credentials | zero padding`
  to at least **64** bytes. The decoder rejects shorter, non-zero padding, bad lengths and a zero nonce. The first Hello has
  no cookie and **no credentials**.
* **Challenge payload** (24) = `nonce (8) | cookie (16)`.
* **Welcome payload** (56) = `nonce (8) | session ID (8) | session key (32) | player ID (8, 0 = anonymous)`.
* **Reject payload** (9) = `nonce (8) | reason (1)`.
* The client accepts Challenge, Welcome and Reject **only if the echoed nonce is its own**, and pins the server's address
  from the first valid one.
* **Cookie** = `HMAC-SHA-256(server secret, "DWE cookie v3" | epoch (8) | nonce (8) | "address:port")[0..16]`, where
  `epoch = floor(seconds / 10)`. Valid for the epoch it was issued in and the next. Bound to the endpoint the Hello came
  from and to the nonce.
* A Hello retransmission (same endpoint, same nonce, valid cookie) for an existing session is answered with the same
  Welcome. A different nonce from the same endpoint replaces the old session (a restarted client).
* The client retransmits the Hello (250 ms, doubling up to 1 s) and answers each Challenge at once; credentials are sent
  only with a cookie.

Anti-amplification: the server sends nothing to a datagram that is not a well-formed Hello of at least 64 payload bytes;
Challenge (36 bytes on the wire), Reject (21) and Welcome (68) are never larger than the smallest Hello (76).

## Authenticated packets (session phase)

Every packet of a type marked "yes" above carries, after its normal payload, a **16-byte trailer**:

```
payload || packet_number (8, never reused per direction, first = 1) || tag (8)
tag = HMAC-SHA-256(direction key, version | type | sequence | packet_number | payload-without-trailer)[0..8]
```
* Keys: `c2s = HMAC(session key, "DWE v3 client->server")`, `s2c = HMAC(session key, "DWE v3 server->client")`.
* The session ID is the first 8 bytes of the payload of every such packet; it is read before verification to find the key.
* A receiver verifies the tag (constant time), then checks the packet number against a **1024-wide replay window**, and only
  then acts on the packet. Failures are dropped silently. Retransmissions are new packets with new packet numbers.
* Because of the trailer a message must fit `1200 - 12 - 16 - 9 = 1163` bytes of application data.

## Sessions and liveness

* A session is refreshed only by authenticated, fresh packets (not by Hello, forged or replayed packets).
* Client: Ping every 0.5 s when idle; 10 s without any verified packet -> "server timeout". Server: 15 s idle -> expired.
* A reliable channel fails (and with it the session) when a message has been retransmitted 10 times without any
  acknowledgement progress **and** no verified packet arrived from the peer for 5 s, or when any message has been
  outstanding for 30 s.
* One session per player (when a player ID is known): the newest login wins (old session gets Disconnect(Replaced)) or the
  new one is refused, per server configuration.

## Channels, Ack, reliability

Unchanged from DWEP v2 (see `dwep-v2.md`): seven channels with fixed delivery modes, 32-bit per-channel sequence numbers,
cumulative + 64-bit selective acknowledgements, window 64.

## Changes from v2

Version byte 2 -> 3; Hello carries a nonce, cookie and credentials and is padded; new Challenge and Reject; Welcome carries
a nonce echo, key and player ID; trailer on session packets; Disconnect reason `Replaced`; the server sends no Error and no
reply to unauthenticated session packets; a Disconnect for an already closed session is no longer confirmed;
`kMaxChannelDataSize` 1179 -> 1163.
