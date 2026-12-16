// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <rse/core/component.hpp>
#include <rse/cpu/r3000a.hpp>

#include <array>
#include <span>
#include <vector>

namespace rse::ps1 {

// Headless PS1 board with instruction-boundary CPU scheduling and OTC DMA.
class Machine final : private cpu::R3000aBus {
public:
    static constexpr std::size_t rom_size = 512 * 1024;
    static constexpr std::size_t ram_size = 2 * 1024 * 1024;

    // Reset ROM is copied and must contain exactly rom_size bytes.
    explicit Machine(std::span<const std::uint8_t> rom);
    Machine(const Machine&) = delete;
    Machine& operator=(const Machine&) = delete;

    void reset();
    // Advance through target (inclusive), or stop with a fault on an unsupported instruction.
    // One instruction/bus grant per tick is the initial timing model.
    void advance_to(Tick target);
    [[nodiscard]] Tick tick() const { return tick_; }
    [[nodiscard]] bool faulted() const { return faulted_; }
    [[nodiscard]] const cpu::R3000aState& cpu_state() const { return cpu_.state(); }
    [[nodiscard]] std::span<const std::uint8_t> ram() const { return ram_; }
    [[nodiscard]] std::span<const std::uint8_t> scratchpad() const { return scratchpad_; }

private:
    struct Timer {
        std::uint16_t counter{};
        std::uint16_t mode{0x400};
        std::uint16_t target{};
        unsigned hold{};
        bool reset_at_next_clock{};
        bool fired{};
        bool clock();
        std::uint32_t read(unsigned offset, unsigned lanes);
        void write(unsigned offset, std::uint32_t value, std::uint32_t mask);
    };

    struct DmaChannel {
        std::uint32_t address{};
        std::uint32_t block{};
        std::uint32_t control{};
    };

    std::uint32_t fetch_word(std::uint32_t address) override;
    std::uint32_t read_word(std::uint32_t address, unsigned lanes) override;
    void write_word(std::uint32_t address, std::uint32_t value, unsigned lanes) override;
    bool clock_otc();
    void update_dma_irq();
    void clock_timers();

    std::vector<std::uint8_t> rom_;
    std::vector<std::uint8_t> ram_;
    std::array<std::uint8_t, 1024> scratchpad_{};
    std::array<Timer, 3> timers_{};
    std::array<DmaChannel, 7> dma_{};
    std::uint32_t dma_control_{};
    std::uint32_t dma_interrupt_{};
    std::uint32_t otc_address_{};
    unsigned otc_remaining_{};
    std::uint32_t interrupt_status_{};
    std::uint32_t interrupt_mask_{};
    std::uint32_t cache_control_{};
    Tick tick_{};
    bool faulted_{};
    cpu::R3000a cpu_;
};

} // namespace rse::ps1
