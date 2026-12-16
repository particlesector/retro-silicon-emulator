// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <initializer_list>

namespace rse::devices {

// Host registers and command responses of a closed, empty PlayStation drive.
class Ps1EmptyCdrom {
public:
    [[nodiscard]] std::uint8_t read(unsigned port);
    void write(unsigned port, std::uint8_t value);
    void clock();
    [[nodiscard]] bool irq() const { return (interrupt_flags_ & interrupt_enable_) != 0; }

private:
    void respond(unsigned interrupt, std::initializer_list<std::uint8_t> response);
    void complete_command();

    std::array<std::uint8_t, 16> parameters_{}, response_{};
    unsigned parameter_count_{}, response_size_{}, response_index_{};
    unsigned index_{}, interrupt_flags_{}, interrupt_enable_{};
    unsigned command_{}, next_response_{}, cycles_{};
    unsigned mode_{};
};

} // namespace rse::devices
