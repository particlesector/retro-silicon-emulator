// SPDX-License-Identifier: Apache-2.0
#include <rse/devices/ps1_card.hpp>
#include <algorithm>

namespace rse::devices {
Ps1Card::Ps1Card() {
    bytes_[0] = 'M';
    bytes_[1] = 'C';
    bytes_[127] = 'M' ^ 'C';
    for (unsigned frame = 1; frame < 16; ++frame) {
        const auto base = frame * 128;
        bytes_[base] = 0xa0;
        bytes_[base + 8] = bytes_[base + 9] = 0xff;
        bytes_[base + 127] = 0xa0;
    }
    for (unsigned frame = 16; frame < 36; ++frame)
        std::fill_n(bytes_.begin() + frame * 128, 4, std::uint8_t{0xff});
    std::copy_n(bytes_.begin(), 128, bytes_.begin() + 63 * 128);
}

void Ps1Card::load(std::span<const std::uint8_t, size> bytes) {
    std::ranges::copy(bytes, bytes_.begin());
    dirty_ = false;
    fresh_ = true;
    deselect();
}

void Ps1Card::deselect() {
    step_ = command_ = address_ = checksum_ = 0;
    valid_write_ = false;
}

std::pair<std::uint8_t, bool> Ps1Card::exchange(std::uint8_t tx) {
    const unsigned step = step_++;
    if (step == 0) {
        command_ = tx;
        return {static_cast<std::uint8_t>(fresh_ ? 8 : 0), tx == 'R' || tx == 'W' || tx == 'S'};
    }
    if (step == 1) return {static_cast<std::uint8_t>(0x5a), true};
    if (step == 2) return {static_cast<std::uint8_t>(0x5d), true};
    if (command_ == 'S') {
        constexpr std::array<std::uint8_t, 6> id{0x5c, 0x5d, 4, 0, 0, 0x80};
        return step < 9 ? std::pair{id[step - 3], step != 8} : std::pair<std::uint8_t, bool>{std::uint8_t{0xff}, false};
    }
    if (step == 3) {
        address_ = unsigned(tx) << 8;
        checksum_ = tx;
        return {static_cast<std::uint8_t>(0), true};
    }
    if (step == 4) {
        address_ |= tx;
        checksum_ ^= tx;
        return {static_cast<std::uint8_t>(address_ >> 8), true};
    }
    const bool in_range = address_ < size / 128;
    if (command_ == 'R') {
        if (step == 5) return {static_cast<std::uint8_t>(0x5c), true};
        if (step == 6) return {static_cast<std::uint8_t>(0x5d), true};
        if (step == 7) return {in_range ? static_cast<std::uint8_t>(address_ >> 8) : std::uint8_t{0xff}, true};
        if (step == 8) return {in_range ? static_cast<std::uint8_t>(address_) : std::uint8_t{0xff}, in_range};
        if (!in_range) return {static_cast<std::uint8_t>(0xff), false};
        if (step <= 136) {
            const auto byte = bytes_[address_ * 128 + step - 9];
            checksum_ ^= byte;
            return {byte, true};
        }
        if (step == 137) return {checksum_, true};
        if (step == 138) return {static_cast<std::uint8_t>(0x47), false};
    }
    if (command_ == 'W') {
        if (step <= 132) {
            const auto previous = step == 5 ? static_cast<std::uint8_t>(address_) : pending_[step - 6];
            pending_[step - 5] = tx;
            checksum_ ^= tx;
            return {previous, true};
        }
        if (step == 133) {
            valid_write_ = checksum_ == tx;
            return {pending_.back(), true};
        }
        if (step == 134) return {static_cast<std::uint8_t>(0x5c), true};
        if (step == 135) return {static_cast<std::uint8_t>(0x5d), true};
        if (step == 136) {
            if (!in_range) return {static_cast<std::uint8_t>(0xff), false};
            if (!valid_write_) return {static_cast<std::uint8_t>(0x4e), false};
            auto target = bytes_.begin() + address_ * 128;
            if (!std::equal(pending_.begin(), pending_.end(), target)) {
                std::ranges::copy(pending_, target);
                dirty_ = true;
            }
            fresh_ = false;
            return {static_cast<std::uint8_t>(0x47), false};
        }
    }
    return {static_cast<std::uint8_t>(0xff), false};
}
}
