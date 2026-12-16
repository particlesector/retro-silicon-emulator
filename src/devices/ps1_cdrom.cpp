// SPDX-License-Identifier: Apache-2.0
#include <rse/devices/ps1_cdrom.hpp>

#include <algorithm>

namespace rse::devices {

std::uint8_t Ps1EmptyCdrom::read(unsigned port) {
    switch (port) {
    case 0:
        return static_cast<std::uint8_t>(index_ | (!parameter_count_ ? 8 : 0)
            | (parameter_count_ < parameters_.size() ? 16 : 0)
            | (response_index_ < response_size_ ? 32 : 0) | (command_ ? 128 : 0));
    case 1: return response_index_ < response_size_ ? response_[response_index_++] : 0;
    case 2: return 0;
    case 3: return static_cast<std::uint8_t>(0xe0 | ((index_ & 1) ? interrupt_flags_ : interrupt_enable_));
    default: return 0;
    }
}

void Ps1EmptyCdrom::write(unsigned port, std::uint8_t value) {
    if (port == 0) {
        index_ = value & 3;
    } else if (port == 1 && index_ == 0) {
        command_ = value;
        cycles_ = command_ == 0x0a ? 80'000 : 25'000;
        next_response_ = 0;
    } else if (port == 2 && index_ == 0) {
        if (parameter_count_ < parameters_.size()) parameters_[parameter_count_++] = value;
    } else if (port == 2 && index_ == 1) {
        interrupt_enable_ = value & 31;
    } else if (port == 3 && index_ == 1) {
        interrupt_flags_ &= ~(value & 31u);
        if (value & 0x40) parameter_count_ = 0;
    }
}

void Ps1EmptyCdrom::clock() {
    if (cycles_ && !--cycles_) {
        if (interrupt_flags_) {
            cycles_ = 1;
            return;
        }
        if (next_response_) {
            if (next_response_ == 0x1a) respond(5, {8, 0x40, 0, 0, 0, 0, 0, 0});
            else respond(2, {0});
            next_response_ = 0;
        } else {
            complete_command();
        }
    }
}

void Ps1EmptyCdrom::respond(unsigned interrupt, std::initializer_list<std::uint8_t> response) {
    response_index_ = 0;
    response_size_ = static_cast<unsigned>(response.size());
    std::ranges::copy(response, response_.begin());
    interrupt_flags_ = interrupt;
}

void Ps1EmptyCdrom::complete_command() {
    switch (command_) {
    case 0x01: case 0x02: case 0x0b: case 0x0c: case 0x0d: case 0x1c:
        respond(3, {0});
        break;
    case 0x08: case 0x09: case 0x0a: case 0x1a: case 0x1e:
        if (command_ == 0x0a) mode_ = 0x20;
        respond(3, {0});
        cycles_ = command_ == 0x1a ? 19'000 : 100'000;
        next_response_ = command_;
        break;
    case 0x0e:
        if (parameter_count_ == 1) {
            mode_ = parameters_[0];
            respond(3, {0});
        } else {
            respond(5, {1, 0x20});
        }
        break;
    case 0x0f:
        respond(3, {0, static_cast<std::uint8_t>(mode_), 0, 0, 0});
        break;
    case 0x19:
        if (parameter_count_ == 1 && parameters_[0] == 0x20) respond(3, {0x95, 0x05, 0x16, 0xc1});
        else respond(5, {1, 0x10});
        break;
    case 0x03: case 0x06: case 0x07: case 0x10: case 0x11: case 0x13:
    case 0x14: case 0x15: case 0x16: case 0x1b:
        respond(5, {1, 0x80});
        break;
    default:
        respond(5, {1, 0x40});
        break;
    }
    command_ = 0;
    parameter_count_ = 0;
}

} // namespace rse::devices
