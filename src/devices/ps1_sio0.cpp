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
    auto* card = card_;
    *this = {};
    card_ = card;
    if (card_) card_->deselect();
}

void Ps1Sio0::write_mode(std::uint16_t value) {
    mode_ = value & 0x13f;
}

void Ps1Sio0::attach_card(Ps1Card* card) {
    if (card_) card_->deselect();
    card_ = card;
    card_selected_ = false;
    if (card_) card_->deselect();
}

void Ps1Sio0::set_analog(std::optional<std::array<std::uint8_t, 4>> axes) {
    if (axes.has_value() != axes_.has_value()) {
        analog_mode_ = axes.has_value();
        analog_lock_ = config_mode_ = false;
        rumble_map_.fill(0xff);
    }
    axes_ = axes;
}

void Ps1Sio0::write_control(std::uint16_t value) {
    if (value & reset_command) {
        const auto attached_buttons = buttons_;
        const auto attached_axes = axes_;
        const auto attached_mode = analog_mode_;
        const auto attached_config = config_mode_;
        const auto attached_lock = analog_lock_;
        const auto attached_rumble = rumble_map_;
        reset();
        buttons_ = attached_buttons;
        axes_ = attached_axes;
        analog_mode_ = attached_mode;
        config_mode_ = attached_config;
        analog_lock_ = attached_lock;
        rumble_map_ = attached_rumble;
        return;
    }
    if ((value ^ control_) & (select_enable | port_select)) {
        pad_stage_ = 0;
        card_selected_ = false;
        if (card_) card_->deselect();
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
        if (card_selected_) {
            const auto reply = card_->exchange(transmit_);
            response = reply.first;
            ack = reply.second;
            if (!ack) card_selected_ = false;
        } else if (pad_stage_ == 0 && transmit_ == 0x81 && card_) {
            pad_stage_ = 9;
            card_selected_ = ack = true;
        } else {
            const auto reply = exchange_pad(transmit_);
            response = reply.first;
            ack = reply.second;
        }
    }
    if (control_ & (force_receive | select_enable)) push_receive(response);
    control_ &= static_cast<std::uint16_t>(~force_receive);
    if (ack) ack_delay_ = ack_latency;
}

std::pair<std::uint8_t, bool> Ps1Sio0::exchange_pad(std::uint8_t byte) {
    const auto stage = pad_stage_++;
    if (stage == 0) {
        if (byte == 1) return {static_cast<std::uint8_t>(0xff), true};
        pad_stage_ = 9;
        return {static_cast<std::uint8_t>(0xff), false};
    }
    if (stage == 1) {
        pad_command_ = byte;
        const bool configuration = axes_ && config_mode_;
        if (byte != 0x42 && !(axes_ && byte == 0x43) &&
            !(configuration && byte >= 0x44 && byte <= 0x4d)) {
            pad_stage_ = 9;
            return {static_cast<std::uint8_t>(0xff), false};
        }
        pad_length_ = configuration || analog_mode_ ? 9 : 5;
        pad_reply_ = {};
        if (byte == 0x42 || (byte == 0x43 && !configuration)) {
            const auto buttons = static_cast<std::uint16_t>(~buttons_);
            pad_reply_[0] = static_cast<std::uint8_t>(buttons);
            pad_reply_[1] = static_cast<std::uint8_t>(buttons >> 8);
            if (axes_) std::copy(axes_->begin(), axes_->end(), pad_reply_.begin() + 2);
        } else if (byte == 0x45) {
            pad_reply_ = {3, 2, static_cast<std::uint8_t>(analog_mode_), 2, 1, 0};
        } else if (byte == 0x47) {
            pad_reply_ = {0, 0, 2, 0, 1, 0};
        } else if (byte == 0x4d) {
            pad_reply_ = rumble_map_;
        }
        return {static_cast<std::uint8_t>(configuration ? 0xf3 : analog_mode_ ? 0x73 : 0x41), true};
    }
    if (stage == 2) return {static_cast<std::uint8_t>(0x5a), true};
    if (stage >= pad_length_ || stage >= 9) {
        pad_stage_ = 9;
        return {static_cast<std::uint8_t>(0xff), false};
    }
    const auto i = stage - 3;
    if (i == 0 && pad_command_ == 0x43) config_mode_ = byte == 1;
    if (pad_command_ == 0x44) {
        if (i == 0 && byte <= 1) analog_mode_ = byte == 1;
        if (i == 1) analog_lock_ = byte == 3;
    }
    if (i == 0 && pad_command_ == 0x46)
        pad_reply_ = byte ? std::array<std::uint8_t, 6>{0, 0, 1, 1, 1, 0x14}
                          : std::array<std::uint8_t, 6>{0, 0, 1, 2, 0, 0x0a};
    if (i == 0 && pad_command_ == 0x4c) pad_reply_[3] = byte ? 7 : 4;
    if (pad_command_ == 0x4d) rumble_map_[i] = byte;
    const bool more = stage + 1 < pad_length_;
    if (!more) pad_stage_ = 9;
    return {pad_reply_[i], more};
}

void Ps1Sio0::update_irq() {
    const unsigned threshold = 1u << ((control_ >> 8) & 3);
    if (((control_ & 0x400) && !queued_) || ((control_ & 0x800) && rx_count_ >= threshold)
        || ((control_ & 0x1000) && ack_ticks_)) irq_ = true;
}

} // namespace rse::devices
