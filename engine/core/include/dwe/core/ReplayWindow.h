#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace dwe::core {

// Anti-replay window over 64-bit packet numbers (the technique of IPsec / DTLS / SRTP).
//
// Every authenticated packet carries a packet number that the sender never reuses. The receiver
// accepts each number at most once: numbers newer than the highest seen move the window forward,
// numbers inside the window are accepted once (so reordering is tolerated), numbers older than the
// window are rejected (they can no longer be told apart from replays).
//
// Call check_and_mark() only AFTER the packet's tag has been verified; otherwise an attacker could
// advance the window with forged numbers.
class ReplayWindow {
public:
    static constexpr std::uint64_t kWidth = 1024;  // wide enough for heavy reordering at game packet rates
    enum class Result { Accepted, Replay, TooOld };

    Result check_and_mark(std::uint64_t packet_number) noexcept {
        if (!initialized_) {
            initialized_ = true;
            highest_ = packet_number;
            words_.fill(0);
            words_[0] = 1;
            return Result::Accepted;
        }
        if (packet_number > highest_) {
            shift(packet_number - highest_);
            highest_ = packet_number;
            words_[0] |= 1;
            return Result::Accepted;
        }
        const std::uint64_t age = highest_ - packet_number;  // 0 == the highest itself
        if (age >= kWidth) return Result::TooOld;
        std::uint64_t& word = words_[static_cast<std::size_t>(age / 64)];
        const std::uint64_t mask = std::uint64_t{1} << (age % 64);
        if (word & mask) return Result::Replay;
        word |= mask;
        return Result::Accepted;
    }

    bool initialized() const noexcept { return initialized_; }
    std::uint64_t highest() const noexcept { return highest_; }

private:
    // Moves every bit `by` positions towards "older" (bit i <=> highest - i was seen).
    void shift(std::uint64_t by) noexcept {
        if (by >= kWidth) {
            words_.fill(0);
            return;
        }
        const std::size_t word_shift = static_cast<std::size_t>(by / 64);
        const unsigned bit_shift = static_cast<unsigned>(by % 64);
        for (std::size_t i = words_.size(); i-- > 0;) {
            std::uint64_t value = 0;
            if (i >= word_shift) {
                value = words_[i - word_shift] << bit_shift;
                if (bit_shift != 0 && i > word_shift) value |= words_[i - word_shift - 1] >> (64 - bit_shift);
            }
            words_[i] = value;
        }
    }

    bool initialized_{false};
    std::uint64_t highest_{0};
    std::array<std::uint64_t, kWidth / 64> words_{};
};

} // namespace dwe::core
