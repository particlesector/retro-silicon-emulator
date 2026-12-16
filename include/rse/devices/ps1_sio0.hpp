// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace rse::devices {

// Synchronous controller bus with a standard digital pad on port 1.
class Ps1Sio0 {
public:
    void reset();
    // Set bits denote pressed buttons, in the standard PS1 poll bit order.
    void set_buttons(std::uint16_t pressed) { buttons_ = pressed; }
    void write_data(std::uint8_t byte);
    [[nodiscard]] std::uint32_t read_data();
    [[nodiscard]] std::uint32_t status() const;
    void write_mode(std::uint16_t value);
    void write_control(std::uint16_t value);
    void write_reload(std::uint16_t value) { reload_ = value; }
    [[nodiscard]] std::uint16_t mode() const { return mode_; }
    [[nodiscard]] std::uint16_t control() const { return control_; }
    [[nodiscard]] std::uint16_t reload() const { return reload_; }
    [[nodiscard]] bool irq() const { return irq_; }
    void clock();

private:
    void start_transmit();
    void finish_transmit();
    void push_receive(std::uint8_t value);
    void update_irq();

    std::uint16_t buttons_{}, polled_buttons_{};
    std::uint16_t mode_{}, control_{}, reload_{};
    std::array<std::uint8_t, 8> rx_{};
    unsigned rx_head_{}, rx_count_{};
    std::optional<std::uint8_t> queued_;
    std::uint8_t transmit_{};
    unsigned transmit_ticks_{}, ack_delay_{}, ack_ticks_{};
    unsigned pad_stage_{};
    bool irq_{};
};

} // namespace rse::devices
