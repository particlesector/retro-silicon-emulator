// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace rse::audio {

// SPU register and sound-RAM port. Voice processing is independent of this interface.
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

private:
    void advance_address();
    void write_halfword(std::uint16_t value);
    std::uint16_t read_halfword();

    std::array<std::uint16_t, 320> registers_{};
    std::array<std::uint16_t, 32> fifo_{};
    std::vector<std::uint16_t> ram_;
    unsigned fifo_count_{}, address_{};
    bool irq_{};
};

} // namespace rse::audio
