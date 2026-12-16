// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>

namespace rse::video {

class Ps1Mdec {
public:
    void reset();
    void write_command(std::uint32_t word);
    void write_control(std::uint32_t word);
    [[nodiscard]] std::uint32_t read_data();
    [[nodiscard]] std::uint32_t status() const;
    [[nodiscard]] bool dma_in() const;
    [[nodiscard]] bool dma_out() const;
    void clock();

private:
    using Block = std::array<int, 64>;
    void abort_command();
    void pump();
    std::uint16_t take_halfword();
    void decode_halfword(std::uint16_t value);
    void idct(Block& block) const;
    void pack_output();

    std::array<std::uint16_t, 256> input_{};
    std::array<std::uint32_t, 192> output_{};
    std::array<std::uint8_t, 128> quant_{};
    std::array<int, 64> scale_{};
    std::array<Block, 6> blocks_{};
    unsigned input_head_{}, input_count_{}, output_index_{}, output_size_{}, output_delay_{};
    unsigned command_{}, depth_{}, parameters_{}, table_index_{}, status_count_{};
    unsigned block_{}, coefficient_{64}, quant_scale_{};
    bool signed_output_{}, set_mask_{}, dma_in_enabled_{}, dma_out_enabled_{};
};

} // namespace rse::video
