// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <rse/audio/ps1_spu_port.hpp>
#include <rse/core/component.hpp>
#include <rse/cpu/r3000a.hpp>
#include <rse/devices/ps1_sio0.hpp>
#include <rse/devices/ps1_cdrom.hpp>
#include <rse/video/ps1_gpu.hpp>
#include <rse/video/ps1_mdec.hpp>

#include <array>
#include <functional>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace rse::ps1 {

// Headless PS1 board with instruction-boundary CPU and DMA scheduling.
class Machine final : private cpu::R3000aBus {
public:
    static constexpr std::size_t rom_size = 512 * 1024;
    static constexpr std::size_t ram_size = 2 * 1024 * 1024;

    // Reset ROM is copied and must contain exactly rom_size bytes.
    explicit Machine(std::span<const std::uint8_t> rom, media::Ps1Disc* disc = nullptr);
    Machine(const Machine&) = delete;
    Machine& operator=(const Machine&) = delete;

    void reset();
    // Advance through target (inclusive), or stop with a fault on an unsupported instruction.
    // One instruction/bus grant per tick is the initial timing model.
    void advance_to(Tick target);
    [[nodiscard]] Tick tick() const { return tick_; }
    [[nodiscard]] bool faulted() const { return faulted_; }
    [[nodiscard]] std::uint32_t interrupt_status() const { return interrupt_status_; }
    [[nodiscard]] const cpu::R3000aState& cpu_state() const { return cpu_.state(); }
    [[nodiscard]] std::span<const std::uint8_t> ram() const { return ram_; }
    [[nodiscard]] std::span<const std::uint8_t> scratchpad() const { return scratchpad_; }
    [[nodiscard]] const video::Ps1Gpu& gpu() const { return gpu_; }
    [[nodiscard]] unsigned sectors_read() const { return cdrom_.sectors_read(); }
    // Input changes take effect at the current machine tick.
    void set_pad_buttons(std::uint16_t pressed) { sio0_.set_buttons(pressed); }
    // Right X/Y followed by left X/Y, centered at 128. No axes selects a digital pad.
    void set_pad_axes(std::optional<std::array<std::uint8_t, 4>> axes) { sio0_.set_analog(axes); }
    // The caller retains ownership and keeps the card alive until detached.
    void attach_card(devices::Ps1Card* card) { sio0_.attach_card(card); }
    // Called synchronously on each 44.1 kHz sample boundary. The callback must not reenter the machine.
    void set_audio_sink(std::function<void(Tick, audio::Ps1SpuPort::Stereo)> sink) { audio_sink_ = std::move(sink); }

private:
    struct Timer {
        std::uint16_t counter{};
        std::uint16_t mode{0x400};
        std::uint16_t target{};
        unsigned hold{};
        bool reset_at_next_clock{};
        bool fired{};
        bool released{};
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
    bool clock_gpu_dma();
    bool clock_device_dma(unsigned index);
    bool clock_dma();
    void finish_dma(unsigned channel, bool bus_error);
    void update_dma_irq();
    void clock_timers(const video::Ps1Gpu::Signals& signals);

    std::vector<std::uint8_t> rom_;
    std::vector<std::uint8_t> ram_;
    std::array<std::uint8_t, 1024> scratchpad_{};
    std::array<Timer, 3> timers_{};
    std::array<DmaChannel, 7> dma_{};
    std::uint32_t dma_control_{};
    std::uint32_t dma_interrupt_{};
    std::uint32_t otc_address_{};
    unsigned otc_remaining_{};
    struct GpuDma {
        std::uint32_t address{}, next{};
        unsigned words{}, blocks{};
        bool active{};
    } gpu_dma_;
    struct DeviceDma {
        std::uint32_t address{};
        unsigned words{}, blocks{}, wait{};
    };
    std::array<DeviceDma, 5> device_dma_{};
    std::uint32_t interrupt_status_{};
    std::uint32_t interrupt_mask_{};
    std::array<std::uint32_t, 9> memory_control_{};
    std::uint32_t ram_control_{};
    Tick tick_{};
    bool faulted_{};
    video::Ps1Gpu gpu_;
    bool gpu_irq_{};
    devices::Ps1Sio0 sio0_;
    bool sio0_irq_{};
    devices::Ps1Cdrom cdrom_;
    video::Ps1Mdec mdec_;
    bool cd_irq_{};
    audio::Ps1SpuPort spu_;
    std::function<void(Tick, audio::Ps1SpuPort::Stereo)> audio_sink_;
    bool spu_irq_{};
    cpu::R3000a cpu_;
};

} // namespace rse::ps1
