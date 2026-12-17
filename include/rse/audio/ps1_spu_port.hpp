// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace rse::audio {

// PlayStation sound RAM, register interface and 44.1 kHz mixer.
class Ps1SpuPort {
public:
    Ps1SpuPort();
    void reset();
    [[nodiscard]] std::uint16_t read(unsigned offset) const;
    void write(unsigned offset, std::uint16_t value, std::uint16_t mask);
    [[nodiscard]] bool dma_request(bool to_sound_ram) const;
    std::uint32_t dma_read();
    void dma_write(std::uint32_t value);
    [[nodiscard]] bool irq() const { return irq_; }
    using Stereo = std::array<std::int16_t, 2>;
    [[nodiscard]] Stereo sample(Stereo cd = {});

private:
    void advance_address();
    void write_halfword(std::uint16_t value);
    std::uint16_t read_halfword();
    void check_irq(unsigned address);
    enum class Phase { off, attack, decay, sustain, release };
    struct Voice {
        std::array<std::int16_t, 31> samples{};
        unsigned address{}, pitch{}, envelope_clock{}, flags{};
        int old{}, older{}, level{};
        Phase phase{};
        bool decoded{};
    };
    void decode(Voice& voice, unsigned index);
    void envelope(Voice& voice, unsigned index);
    int voice_sample(unsigned index, int previous);
    void reverb(std::array<int, 2> send);

    std::array<std::uint16_t, 320> registers_{};
    std::array<std::uint16_t, 32> fifo_{};
    std::vector<std::uint16_t> ram_;
    unsigned fifo_count_{}, address_{};
    bool irq_{};
    std::array<Voice, 24> voices_{};
    unsigned key_on_{}, key_off_{}, ended_{}, reverb_position_{}, capture_position_{};
    bool reverb_phase_{};
    Stereo wet_{};
};

} // namespace rse::audio
