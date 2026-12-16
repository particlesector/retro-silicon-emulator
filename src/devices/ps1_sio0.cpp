// SPDX-License-Identifier: Apache-2.0
#include <rse/devices/ps1_sio0.hpp>

#include <algorithm>

namespace rse::devices {
namespace {
constexpr unsigned transmit_enable = 1;
constexpr unsigned select_enable = 2;
constexpr unsigned force_receive = 4;
constexpr unsigned ack_irq = 1u << 4;
constexpr unsigned reset_command = 1u << 6;
constexpr unsigned port_select = 1u << 13;
constexpr unsigned ack_latency = 450;
// The digital pad holds ACK for about two microseconds at the board clock.
constexpr unsigned ack_duration = 68;
}

void Ps1Sio0::reset() {
    *this = {};
}

void Ps1Sio0::write_mode(std::uint16_t value) {
    mode_ = value & 0x13f;
}

void Ps1Sio0::write_control(std::uint16_t value) {
    if (value & reset_command) {
        const auto attached_buttons = buttons_;
        reset();
        buttons_ = attached_buttons;
        return;
    }
    if ((value ^ control_) & (select_enable | port_select)) {
        pad_stage_ = 0;
        ack_delay_ = ack_ticks_ = 0;
    }
    control_ = value & 0x3f07;
    if (value & ack_irq) irq_ = false;
    start_transmit();
    update_irq();
}

void Ps1Sio0::write_data(std::uint8_t byte) {
    queued_ = byte;
    start_transmit();
    update_irq();
}

std::uint32_t Ps1Sio0::read_data() {
    std::uint32_t result = 0xffffffff;
    for (unsigned i = 0; i < std::min(rx_count_, 4u); ++i) {
        const auto shift = i * 8;
        result = (result & ~(0xffu << shift)) | (std::uint32_t{rx_[(rx_head_ + i) % rx_.size()]} << shift);
    }
    if (rx_count_) {
        rx_head_ = (rx_head_ + 1) % static_cast<unsigned>(rx_.size());
        --rx_count_;
    }
    return result;
}

std::uint32_t Ps1Sio0::status() const {
    return (!queued_ ? 1u : 0u) | (rx_count_ ? 2u : 0u) | (!queued_ && !transmit_ticks_ ? 4u : 0u)
        | (ack_ticks_ ? 0x80u : 0u) | (irq_ ? 0x200u : 0u);
}

void Ps1Sio0::start_transmit() {
    if (transmit_ticks_ || !queued_ || !(control_ & transmit_enable)) return;
    const unsigned mode_factor = mode_ & 3;
    constexpr std::array<unsigned, 4> factors{1, 1, 16, 64};
    const auto bit_ticks = std::max((reload_ * factors[mode_factor]) & ~1u, 1u);
    transmit_ticks_ = bit_ticks * (5 + ((mode_ >> 2) & 3) + ((mode_ >> 4) & 1));
    transmit_ = *queued_;
    queued_.reset();
}

void Ps1Sio0::clock() {
    if (ack_ticks_) --ack_ticks_;
    if (ack_delay_ && !--ack_delay_) ack_ticks_ = ack_duration;
    if (transmit_ticks_ && !--transmit_ticks_) {
        finish_transmit();
        start_transmit();
    }
    update_irq();
}

void Ps1Sio0::push_receive(std::uint8_t value) {
    const unsigned capacity = static_cast<unsigned>(rx_.size());
    const unsigned offset = std::min(rx_count_, capacity - 1);
    rx_[(rx_head_ + offset) % capacity] = value;
    rx_count_ = std::min(rx_count_ + 1, capacity);
}

void Ps1Sio0::finish_transmit() {
    std::uint8_t response = 0xff;
    bool ack = false;
    if ((control_ & (port_select | select_enable)) == select_enable) {
        switch (pad_stage_) {
        case 0:
            if (transmit_ == 1) { pad_stage_ = 1; ack = true; }
            else pad_stage_ = 5;
            break;
        case 1:
            if (transmit_ == 0x42) {
                response = 0x41;
                polled_buttons_ = static_cast<std::uint16_t>(~buttons_);
                pad_stage_ = 2;
                ack = true;
            } else {
                pad_stage_ = 5;
            }
            break;
        case 2: response = 0x5a; pad_stage_ = 3; ack = true; break;
        case 3: response = static_cast<std::uint8_t>(polled_buttons_); pad_stage_ = 4; ack = true; break;
        case 4: response = static_cast<std::uint8_t>(polled_buttons_ >> 8); pad_stage_ = 5; break;
        default: break;
        }
    }
    if (control_ & (force_receive | select_enable)) push_receive(response);
    control_ &= static_cast<std::uint16_t>(~force_receive);
    if (ack) ack_delay_ = ack_latency;
}

void Ps1Sio0::update_irq() {
    const unsigned threshold = 1u << ((control_ >> 8) & 3);
    if (((control_ & 0x400) && !queued_) || ((control_ & 0x800) && rx_count_ >= threshold)
        || ((control_ & 0x1000) && ack_ticks_)) irq_ = true;
}

} // namespace rse::devices
