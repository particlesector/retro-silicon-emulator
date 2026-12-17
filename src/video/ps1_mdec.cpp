// SPDX-License-Identifier: Apache-2.0
#include <rse/video/ps1_mdec.hpp>

#include <algorithm>

namespace rse::video {
namespace {
constexpr std::uint16_t end_block = 0xfe00;
constexpr unsigned block_decode_ticks = 448;
constexpr std::array<unsigned, 64> zigzag_to_row{
    0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,
    12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,
    35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,
    58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63,
};

int sign_extend(unsigned value, unsigned sign) {
    return static_cast<int>((value & (sign * 2 - 1)) ^ sign) - static_cast<int>(sign);
}
}

void Ps1Mdec::reset() {
    *this = {};
}

void Ps1Mdec::abort_command() {
    input_head_ = input_count_ = output_index_ = output_size_ = output_delay_ = 0;
    command_ = depth_ = parameters_ = status_count_ = block_ = 0;
    coefficient_ = 64;
    signed_output_ = set_mask_ = false;
}

void Ps1Mdec::write_control(std::uint32_t word) {
    if (word >> 31) abort_command();
    dma_in_enabled_ = (word & (1u << 30)) != 0;
    dma_out_enabled_ = (word & (1u << 29)) != 0;
}

bool Ps1Mdec::dma_in() const {
    return dma_in_enabled_ && input_.size() - input_count_ >= 64;
}

bool Ps1Mdec::dma_out() const {
    return dma_out_enabled_ && !output_delay_ && output_index_ < output_size_;
}

std::uint32_t Ps1Mdec::status() const {
    const bool output_empty = output_delay_ || output_index_ == output_size_;
    const unsigned current_block = depth_ < 2 ? 4 : (block_ + 4) % 6;
    return (output_empty ? 1u << 31 : 0) | (input_count_ == input_.size() ? 1u << 30 : 0)
        | (command_ ? 1u << 29 : 0) | (dma_in() ? 1u << 28 : 0)
        | (dma_out() ? 1u << 27 : 0) | (depth_ << 25)
        | (signed_output_ ? 1u << 24 : 0) | (set_mask_ ? 1u << 23 : 0) | (current_block << 16)
        | (command_ ? ((parameters_ / 2 - 1) & 0xffff) : status_count_);
}

void Ps1Mdec::write_command(std::uint32_t word) {
    constexpr unsigned capacity = static_cast<unsigned>(std::tuple_size_v<decltype(input_)>);
    if (input_count_ > capacity - 2) return;
    input_[(input_head_ + input_count_) % capacity] = static_cast<std::uint16_t>(word);
    input_[(input_head_ + input_count_ + 1) % capacity] = static_cast<std::uint16_t>(word >> 16);
    input_count_ += 2;
    pump();
}

std::uint32_t Ps1Mdec::read_data() {
    if (output_delay_ || output_index_ == output_size_) return 0xffffffff;
    const auto word = output_[output_index_++];
    if (output_index_ == output_size_) pump();
    return word;
}

void Ps1Mdec::clock() {
    if (output_delay_) --output_delay_;
}

std::uint16_t Ps1Mdec::take_halfword() {
    const auto value = input_[input_head_];
    input_head_ = (input_head_ + 1) % static_cast<unsigned>(input_.size());
    --input_count_;
    return value;
}

void Ps1Mdec::pump() {
    while (input_count_ && output_index_ == output_size_) {
        if (!command_) {
            if (input_count_ < 2) return;
            const std::uint32_t low = take_halfword();
            const auto word = low | (std::uint32_t{take_halfword()} << 16);
            command_ = word >> 29;
            depth_ = (word >> 27) & 3;
            signed_output_ = (word & (1u << 26)) != 0;
            set_mask_ = (word & (1u << 25)) != 0;
            table_index_ = 0;
            block_ = 0;
            coefficient_ = 64;
            status_count_ = word & 0xffff;
            switch (command_) {
            case 1: parameters_ = (word & 0xffff) * 2; break;
            case 2: parameters_ = (word & 1) ? 64 : 32; break;
            case 3: parameters_ = 64; break;
            default: parameters_ = 0; command_ = 0; break;
            }
            if (!parameters_) command_ = 0;
            continue;
        }
        const auto value = take_halfword();
        --parameters_;
        if (command_ == 1) {
            decode_halfword(value);
        } else if (command_ == 2) {
            quant_[table_index_++] = static_cast<std::uint8_t>(value);
            quant_[table_index_++] = static_cast<std::uint8_t>(value >> 8);
        } else {
            scale_[table_index_++] = static_cast<std::int16_t>(value) >> 3;
        }
        if (!parameters_) {
            command_ = 0;
            status_count_ = 0xffff;
        }
    }
}

void Ps1Mdec::decode_halfword(std::uint16_t value) {
    const unsigned quant_offset = depth_ >= 2 && block_ < 2 ? 64 : 0;
    auto& block = blocks_[block_];
    if (coefficient_ == 64) {
        if (value == end_block) return;
        block.fill(0);
        coefficient_ = 0;
        quant_scale_ = value >> 10;
        const auto factor = quant_scale_ ? quant_[quant_offset] : 2;
        block[0] = std::clamp(sign_extend(value, 0x200) * factor, -1024, 1023);
        return;
    }
    coefficient_ += (value >> 10) + 1;
    if (coefficient_ < 64) {
        const auto amplitude = sign_extend(value, 0x200);
        const auto scaled = quant_scale_ ? (amplitude * quant_[quant_offset + coefficient_]
                                            * static_cast<int>(quant_scale_) + 4) >> 3 : amplitude * 2;
        const auto index = quant_scale_ ? zigzag_to_row[coefficient_] : coefficient_;
        block[index] = std::clamp(scaled, -1024, 1023);
    }
    if (coefficient_ >= 63) {
        coefficient_ = 64;
        idct(block);
        if (++block_ == (depth_ < 2 ? 1u : 6u)) {
            pack_output();
            block_ = 0;
        }
    }
}

void Ps1Mdec::idct(Block& block) const {
    Block temporary{};
    const auto pass = [this](const Block& source, Block& destination) {
        for (unsigned row = 0; row < 8; ++row) {
            for (unsigned column = 0; column < 8; ++column) {
                int sum = 0;
                for (unsigned i = 0; i < 8; ++i) sum += source[row + i * 8] * scale_[column + i * 8];
                destination[column + row * 8] = (sum + 0xfff) >> 13;
            }
        }
    };
    pass(block, temporary);
    pass(temporary, block);
}

void Ps1Mdec::pack_output() {
    const auto sample = [this](int value) {
        const auto clamped = std::clamp(sign_extend(static_cast<unsigned>(value), 0x100), -128, 127);
        return (static_cast<unsigned>(clamped) & 255) ^ (signed_output_ ? 0 : 0x80);
    };
    output_.fill(0);
    output_index_ = 0;
    if (depth_ < 2) {
        const auto bits = depth_ == 0 ? 4u : 8u;
        for (unsigned i = 0; i < 64; ++i) {
            auto value = sample(blocks_[0][i]);
            if (bits == 4) value >>= 4;
            output_[i * bits / 32] |= value << ((i * bits) % 32);
        }
        output_size_ = 64 * bits / 32;
        output_delay_ = block_decode_ticks;
        return;
    }
    for (unsigned y = 0; y < 16; ++y) {
        for (unsigned x = 0; x < 16; ++x) {
            const auto y_block = 2 + (y / 8) * 2 + (x / 8);
            const int luminance = blocks_[y_block][(y & 7) * 8 + (x & 7)];
            const auto chroma_index = (y / 2) * 8 + (x / 2);
            const int cr = blocks_[0][chroma_index], cb = blocks_[1][chroma_index];
            const std::array rgb{
                sample(luminance + ((359 * cr + 128) >> 8)),
                sample(luminance + ((-88 * cb - 183 * cr + 128) >> 8)),
                sample(luminance + ((454 * cb + 128) >> 8)),
            };
            const auto pixel = y * 16 + x;
            if (depth_ == 2) {
                for (unsigned i = 0; i < 3; ++i) {
                    const auto byte = pixel * 3 + i;
                    output_[byte / 4] |= rgb[i] << ((byte % 4) * 8);
                }
            } else {
                auto value = set_mask_ ? 0x8000u : 0u;
                for (unsigned i = 0; i < 3; ++i) value |= std::min(31u, (rgb[i] + 4) >> 3) << (i * 5);
                output_[pixel / 2] |= value << ((pixel % 2) * 16);
            }
        }
    }
    output_size_ = depth_ == 2 ? 192 : 128;
    output_delay_ = block_decode_ticks * 6;
}

} // namespace rse::video
