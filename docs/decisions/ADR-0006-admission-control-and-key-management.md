# ADR-0006: Admission control without forgeable state, and key management

**Status:** Accepted (DWE 0.4.1)

## Context
0.4.0 limited every datagram per sender in tables keyed by the datagram's source address, before the handshake cookie or the
packet tag had proven that address. Two consequences were reproduced and measured before this change:
* an attacker forging many source addresses filled the (capped) tables, after which legitimate new endpoints were refused
  (70 000 forged packets sufficed; at 700 000 forged Hello/s only 24 of 100 clients connected);
* an attacker forging one *victim's* address spent the victim's own per-endpoint budget (20 000 forged pps: 2 of 100 genuine
  packets accepted).
Key handling had smaller gaps: randomness through `std::random_device` with no failure path, one cookie secret per process
lifetime, key schedules left in memory, secrets only on the command line.

## Decisions
1. **State keyed by an address exists only after the address is proven.** Before that only fixed-size structures are used.
2. **Two-tier admission.** (a) Stateless envelope check; (b) unknown endpoints may send only `Hello`, limited in a fixed-size
   table indexed by a keyed hash, plus global budgets for cookies and new sessions; (c) packets of an established session draw on
   one global verification budget (CPU guard) and are limited per session only after their tag verified.
3. **Per-endpoint tables remain only for cookie-verified endpoints** (login attempts), where the key cannot be forged.
4. **Random-source failure is an error, never a fallback.** `RandomFn` returns `bool`; the server refuses to start without
   randomness, a login that cannot obtain a session key is rejected before anything else is changed, a failed rotation keeps the old
   secret, a client does not connect without a nonce. The default source is the OS CSPRNG called directly.
5. **Cookie secret rotation with one generation of overlap** (the previous secret is accepted only for one cookie lifetime).
6. **Key material is wiped** (`secure_zero`, written so the optimizer cannot remove it) when it is no longer needed.
7. **Login secrets**: files (permission-checked on POSIX) and the environment, minimum 16 bytes, rotation by accepting up to four
   secrets while signing with one.

## Alternatives considered
* **A bigger table / evicting the oldest entries:** moves the saturation point, does not remove it, and an evicting table lets an
  abuser reset its own bucket by churning the table.
* **Per-IP rather than per-endpoint buckets:** forgeable just the same, and it penalises many players behind one NAT.
* **Drop every unverifiable packet during an attack:** would cut off all sessions; shedding proportionally against a CPU budget
  degrades gracefully.
* **A cheaper pre-filter than the HMAC tag:** gains little (the tag is about one microsecond) and adds a second secret per session.

## Consequences
* Configuration changed: `RateLimitConfig::packets/bytes` are now `session_packets/session_bytes` (per session, after the tag);
  new `verify_global`, `hello_slots`; `ConnectionManager::admit` became `admit_datagram` (takes the raw datagram); the Server
  counts `dropped_unsolicited` separately from `rate_limited`; `--rate-pps/--rate-kbps` are per session.
* Defaults changed: Hello per endpoint 4/s (burst 8), cookie budget 100 000/s (was 20 000/s).
* A flood larger than the server's capacity still slows new connections down in proportion; that is a capacity limit, not a
  limiter weakness, and is documented as such.
