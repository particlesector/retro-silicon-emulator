// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <utility>

namespace rse::devices {
class Ps1Card {
public:
    static constexpr unsigned size = 128 * 1024;
    Ps1Card();
    void deselect();
    // Called after the controller bus has selected the card address.
    std::pair<std::uint8_t, bool> exchange(std::uint8_t tx);
    void load(std::span<const std::uint8_t, size> bytes);
    [[nodiscard]] std::span<const std::uint8_t, size> image() const { return bytes_; }
    [[nodiscard]] bool dirty() const { return dirty_; }
    void mark_clean() { dirty_ = false; }
private:
    std::array<std::uint8_t, size> bytes_{};
    std::array<std::uint8_t, 128> pending_{};
    unsigned step_{}, command_{}, address_{};
    std::uint8_t checksum_{};
    bool valid_write_{}, fresh_{true}, dirty_{};
};
}
