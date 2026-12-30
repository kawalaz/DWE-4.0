// SHA-256 / HMAC-SHA-256 against known and independently generated vectors.
// Expected values come from Python's hashlib/hmac (and match FIPS 180-4 and RFC 4231).
#include "dwe/core/Crypto.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <set>
#include <string>
#include <vector>
#include <utility>

using namespace dwe::core;

namespace {
int failures = 0;
void check(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++failures;
    }
}
std::vector<std::uint8_t> unhex(const std::string& s) {
    std::vector<std::uint8_t> v;
    for (std::size_t i = 0; i + 1 < s.size(); i += 2) v.push_back(static_cast<std::uint8_t>(std::stoi(s.substr(i, 2), nullptr, 16)));
    return v;
}
std::string hex(const Digest256& d) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (auto b : d) { out += digits[b >> 4]; out += digits[b & 15]; }
    return out;
}

struct ShaCase { const char* label; const char* message_hex; const char* digest_hex; };
const ShaCase kSha[] = {
    {"empty", "", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
    {"abc", "616263", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
    {"448-bit FIPS message", "6162636462636465636465666465666765666768666768696768696a68696a6b696a6b6c6a6b6c6d6b6c6d6e6c6d6e6f6d6e6f706e6f7071", "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"},
    {"896-bit FIPS message", "61626364656667686263646566676869636465666768696a6465666768696a6b65666768696a6b6c666768696a6b6c6d6768696a6b6c6d6e68696a6b6c6d6e6f696a6b6c6d6e6f706a6b6c6d6e6f70716b6c6d6e6f7071726c6d6e6f707172736d6e6f70717273746e6f707172737475", "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"},
    {"55 bytes 0..255 pattern", "030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d", "e7313d333c272e639f790978283f9eb392e843d0f29b7016828bb1daa4aac70b"},
    {"56 bytes 0..255 pattern", "030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d84", "4324d65f3c103567f5589c710bc08f8523f929a9272e3af36fc968e52abc6c27"},
    {"57 bytes 0..255 pattern", "030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b", "35df609437dcfea3279283ab79fd554e2bf78f8f7ae2de532d8ee300b09e8f73"},
    {"63 bytes 0..255 pattern", "030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5", "81c80242132f230c3bd41b3e63bbcff16107339549214a99614ff26664625055"},
    {"64 bytes 0..255 pattern", "030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bc", "39e3d7b6b5d075d37d053ad89b24b41bef4f3c29760c84447cab3f3be1882241"},
    {"65 bytes 0..255 pattern", "030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3", "aacca6ff74fdbb296d165a45cecfa04e5127bc008770fbbdd48006f2d2fae95e"},
    {"119 bytes 0..255 pattern", "030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d", "9ce7368e4daf32341631b492e80359dc9f594b48453cd0dd5bf0b19279cc177e"},
    {"120 bytes 0..255 pattern", "030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d44", "7836b787757e95e58b3ca5aec90b1b004e8deba1e50e9675af9cabf1a13a04b5"},
    {"127 bytes 0..255 pattern", "030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e75", "a8d23e75d936f303d248888d9b165ee543f4cbafcad3c9dd2a79bd84faa11d07"},
    {"128 bytes 0..255 pattern", "030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c", "d2742f1f4ac6bb7ca2b239ee18402ba8b3f9f8e652d2a72973c2b9ba11c08cf6"},
    {"1199 bytes 0..255 pattern", "030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e353c434a51585f666d747b828990979ea5acb3bac1c8cfd6dde4ebf2f900070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9e0e7eef5fc030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e353c434a51585f666d747b828990979ea5acb3bac1c8cfd6dde4ebf2f900070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9e0e7eef5fc030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e353c434a51585f666d747b828990979ea5acb3bac1c8cfd6dde4ebf2f900070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9e0e7eef5fc030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e353c434a51585f666d747b828990979ea5acb3bac1c8cfd6dde4ebf2f900070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9e0e7eef5fc030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7bec5", "a47415c7602da8cf4177fcc9f7970ad8519b1c9af19dd2176075b3dd90eb9f5e"},
    {"1200 bytes 0..255 pattern", "030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e353c434a51585f666d747b828990979ea5acb3bac1c8cfd6dde4ebf2f900070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9e0e7eef5fc030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e353c434a51585f666d747b828990979ea5acb3bac1c8cfd6dde4ebf2f900070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9e0e7eef5fc030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e353c434a51585f666d747b828990979ea5acb3bac1c8cfd6dde4ebf2f900070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9e0e7eef5fc030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7bec5ccd3dae1e8eff6fd040b121920272e353c434a51585f666d747b828990979ea5acb3bac1c8cfd6dde4ebf2f900070e151c232a31383f464d545b626970777e858c939aa1a8afb6bdc4cbd2d9e0e7eef5fc030a11181f262d343b424950575e656c737a81888f969da4abb2b9c0c7ced5dce3eaf1f8ff060d141b222930373e454c535a61686f767d848b9299a0a7aeb5bcc3cad1d8dfe6edf4fb020910171e252c333a41484f565d646b727980878e959ca3aab1b8bfc6cdd4dbe2e9f0f7fe050c131a21282f363d444b525960676e757c838a91989fa6adb4bbc2c9d0d7dee5ecf3fa01080f161d242b323940474e555c636a71787f868d949ba2a9b0b7bec5cc", "7e161853efd32eae1c2817bf70571975348aeae9a7826fa344b22d92e911d5ca"},
};
struct HmacCase { const char* label; const char* key_hex; const char* message_hex; const char* mac_hex; };
const HmacCase kHmac[] = {
    {"RFC 4231 #1", "0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b", "4869205468657265", "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"},
    {"RFC 4231 #2", "4a656665", "7768617420646f2079612077616e7420666f72206e6f7468696e673f", "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"},
    {"RFC 4231 #3", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd", "773ea91e36800e46854db8ebd09181a72959098b3ef8c122d9635514ced565fe"},
    {"RFC 4231 #4", "0102030405060708090a0b0c0d0e0f10111213141516171819", "cdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcdcd", "82558a389a443c0ea4cc819899f2083a85f0faa3e578f8077a2e3ff46729665b"},
    {"RFC 4231 #6 (131-byte key)", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "54657374205573696e67204c6172676572205468616e20426c6f636b2d53697a65204b6579202d2048617368204b6579204669727374", "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"},
    {"RFC 4231 #7 (131-byte key, long message)", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "5468697320697320612074657374207573696e672061206c6172676572207468616e20626c6f636b2d73697a65206b657920616e642061206c6172676572207468616e20626c6f636b2d73697a6520646174612e20546865206b6579206e6565647320746f20626520686173686564206265666f7265206265696e6720757365642062792074686520484d414320616c676f726974686d2e", "9b09ffa71b942fcb27635fbcd5b0e944bfdc63644f0713938a7f51535c3a35e2"},
    {"empty key, empty message", "", "", "b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad"},
    {"64-byte key", "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f", "626c6f636b2d73697a65206b6579", "1dad230598e011a4e4eabc6c8da8f55ef9a66a8881d1e16e23ea116ae28231ec"},
};
} // namespace

int main() {
    check(to_bytes(nullptr).empty(), "to_bytes treats a null pointer as an empty string");
    check(to_bytes("").empty(), "to_bytes converts an empty string");
    for (const auto& c : kSha) {
        const auto message = unhex(c.message_hex);
        check(hex(Sha256::hash(message)) == c.digest_hex, std::string("SHA-256: ") + c.label);
        // Feeding the message in odd-sized chunks must give the same digest as one call.
        Sha256 chunked;
        std::size_t i = 0, step = 1;
        while (i < message.size()) {
            const std::size_t n = std::min(step, message.size() - i);
            chunked.update(message.data() + i, n);
            i += n;
            step = step * 5 % 61 + 1;
        }
        check(hex(chunked.finish()) == c.digest_hex, std::string("SHA-256 chunked: ") + c.label);
        chunked.reset();
        chunked.update(message);
        check(hex(chunked.finish()) == c.digest_hex, std::string("SHA-256 reset after finish: ") + c.label);
    }
    {
        // Resetting a partially updated hash must discard and clear the pending block.
        Sha256 reset_partial;
        const auto abandoned = to_bytes("discarded partial input");
        reset_partial.update(abandoned);
        reset_partial.reset();
        check(hex(reset_partial.finish()) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
              "SHA-256 reset discards a pending partial block");
    }
    {
        // A zero-length update is a no-op and may safely use a null data pointer.
        Sha256 empty_update;
        empty_update.update(nullptr, 0);
        check(hex(empty_update.finish()) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
              "SHA-256 zero-length null update is a no-op");
    }
    {
        // A null zero-length update must also preserve an already buffered partial block.
        Sha256 partial_update;
        const auto prefix = to_bytes("abc");
        partial_update.update(prefix);
        partial_update.update(nullptr, 0);
        check(hex(partial_update.finish()) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
              "SHA-256 zero-length null update preserves a pending partial block");
    }
    {   // FIPS 180-4: one million repetitions of 'a'
        Sha256 s;
        const std::vector<std::uint8_t> block(1000, 'a');
        for (int i = 0; i < 1000; ++i) s.update(block);
        check(hex(s.finish()) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "SHA-256: one million 'a'");
    }
    {
        // Default construction must initialize the RFC 2104 empty-key schedule, not an unkeyed SHA state.
        HmacSha256 empty_key;
        check(hex(empty_key.compute(std::span<const std::uint8_t>{})) ==
                  "b613679a0814d9ec772f95d778c35fc5ff1697c493715653c6c712144292c5ad",
              "HMAC-SHA-256 default constructor uses the empty key");
    }
    for (const auto& c : kHmac) {
        check(hex(HmacSha256::mac(unhex(c.key_hex), unhex(c.message_hex))) == c.mac_hex, std::string("HMAC-SHA-256: ") + c.label);
    }
    {
        // Re-keying replaces both short and long HMAC key schedules.
        const auto short_key = unhex(kHmac[1].key_hex);
        const auto long_key = unhex(kHmac[4].key_hex);
        const auto short_message = unhex(kHmac[1].message_hex);
        const auto long_message = unhex(kHmac[4].message_hex);
        HmacSha256 rekeyed(short_key);
        rekeyed.set_key(long_key);
        check(hex(rekeyed.compute(long_message)) == kHmac[4].mac_hex, "HMAC re-key from short to long key");
        rekeyed.set_key(short_key);
        check(hex(rekeyed.compute(short_message)) == kHmac[1].mac_hex, "HMAC re-key from long to short key");
    }

    {   // The precomputed key schedule must be reusable and give the same result every time.
        const auto key = unhex(kHmac[1].key_hex);
        const HmacSha256 h(key);
        const auto message = unhex(kHmac[1].message_hex);
        check(hex(h.compute(message)) == kHmac[1].mac_hex && hex(h.compute(message)) == kHmac[1].mac_hex, "HMAC key schedule is reusable");
        // Parts are concatenated.
        const std::vector<std::uint8_t> a(message.begin(), message.begin() + 5), b(message.begin() + 5, message.end());
        check(hex(h.compute({std::span<const std::uint8_t>(a), std::span<const std::uint8_t>(b)})) == kHmac[1].mac_hex, "HMAC over several parts equals HMAC over the concatenation");
    }

    {
        // Assignment must wipe the destination's previous schedule and preserve the source schedule.
        const auto key = unhex(kHmac[1].key_hex);
        const auto message = unhex(kHmac[1].message_hex);
        const auto long_key = unhex(kHmac[4].key_hex);
        const auto long_message = unhex(kHmac[4].message_hex);
        HmacSha256 source(key);
        HmacSha256 destination(unhex(kHmac[0].key_hex));
        destination = source;
        check(hex(destination.compute(message)) == kHmac[1].mac_hex, "HMAC copy assignment replaces the key schedule");
        check(hex(source.compute(message)) == kHmac[1].mac_hex, "HMAC copy assignment preserves the source");
        HmacSha256 moved;
        moved = std::move(source);
        check(hex(moved.compute(message)) == kHmac[1].mac_hex, "HMAC move assignment transfers the key schedule");
        source.set_key(long_key);
        check(hex(source.compute(long_message)) == kHmac[4].mac_hex, "HMAC moved-from object can be re-keyed and reused");
    }

    // Constant-time comparison semantics, including invalid raw-pointer inputs.
    check(constant_time_equal(nullptr, nullptr, 0), "constant_time_equal accepts null pointers for zero length");
    check(!constant_time_equal(nullptr, nullptr, 1), "constant_time_equal rejects two null pointers for non-zero length");
    const std::uint8_t x[4] = {1, 2, 3, 4}, y[4] = {1, 2, 3, 4}, z[4] = {1, 2, 3, 5}, w[4] = {0, 2, 3, 4};
    check(constant_time_equal(x, y, 4) && !constant_time_equal(x, z, 4) && !constant_time_equal(x, w, 4), "constant_time_equal");
    check(constant_time_equal(x, z, 3) && constant_time_equal(x, z, 0), "constant_time_equal honours the length");
    {
        std::vector<std::uint8_t> a = {1, 2}, b = {1, 2}, c = {1};
        check(constant_time_equal(a, b) && !constant_time_equal(a, c), "span overload compares lengths too");
    }
    std::uint8_t secret[8] = {9, 9, 9, 9, 9, 9, 9, 9};
    secure_zero(secret, sizeof secret);
    check(secret[0] == 0 && secret[7] == 0, "secure_zero clears memory");

    // Random sources.
    check(os_random(nullptr, 0), "the OS random source accepts a null zero-length request");
    check(!os_random(nullptr, 1), "the OS random source rejects a null non-zero request");
    std::uint8_t r1[32], r2[32];
    check(os_random(r1, sizeof r1) && os_random(r2, sizeof r2), "the OS random source delivers");
    check(!constant_time_equal(r1, r2, 32), "two OS random draws differ");
    int ones = 0;
    std::uint8_t big[4096];
    check(os_random(big, sizeof big), "the OS random source fills a 4 KiB buffer");
    for (auto byte : big) for (int b = 0; b < 8; ++b) ones += (byte >> b) & 1;
    check(ones > 4096 * 8 * 45 / 100 && ones < 4096 * 8 * 55 / 100, "OS random output is roughly bit-balanced");
    auto empty_random = deterministic_random(7);
    check(empty_random(nullptr, 0), "the deterministic source accepts a null zero-length request");
    check(!empty_random(nullptr, 1), "the deterministic source rejects a null non-zero request");
    auto d1 = deterministic_random(7), d2 = deterministic_random(7), d3 = deterministic_random(8);
    std::uint8_t a1[40], a2[40], a3[40];
    check(d1(a1, sizeof a1) && d2(a2, sizeof a2) && d3(a3, sizeof a3), "the deterministic source always succeeds");
    check(constant_time_equal(a1, a2, 40) && !constant_time_equal(a1, a3, 40), "deterministic_random is reproducible per seed");
    d1(a1, sizeof a1);
    check(!constant_time_equal(a1, a2, 40), "deterministic_random advances");

    if (failures == 0) std::cout << "All DWE crypto tests passed.\n";
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
