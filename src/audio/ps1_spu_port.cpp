// SPDX-License-Identifier: Apache-2.0
#include <rse/audio/ps1_spu_port.hpp>

#include <algorithm>

namespace rse::audio {
namespace {
constexpr unsigned irq_address = 0x1a4;
constexpr unsigned transfer_address = 0x1a6;
constexpr unsigned transfer_data = 0x1a8;
constexpr unsigned control = 0x1aa;
constexpr unsigned status = 0x1ae;
constexpr unsigned ram_mask = 0x3ffff;
}

Ps1SpuPort::Ps1SpuPort() : ram_(ram_mask + 1) {
    reset();
}

void Ps1SpuPort::reset() {
    std::ranges::fill(ram_, std::uint16_t{});
    registers_ = {};
    fifo_count_ = address_ = 0;
    irq_ = false;
}

std::uint16_t Ps1SpuPort::read(unsigned offset) const {
    if (offset == status) {
        const auto mode = registers_[control / 2] & 63;
        return static_cast<std::uint16_t>(mode | (irq_ ? 0x40 : 0)
            | (dma_request(true) ? 0x180 : 0) | (dma_request(false) ? 0x280 : 0));
    }
    return registers_[offset / 2];
}

void Ps1SpuPort::write(unsigned offset, std::uint16_t value, std::uint16_t mask) {
    if (offset == status) return;
    auto& reg = registers_[offset / 2];
    reg = (reg & ~mask) | (value & mask);
    if (offset == transfer_address) address_ = unsigned(reg) * 4;
    if (offset == control && !(reg & 0x40)) irq_ = false;
    if (offset == transfer_data && fifo_count_ < fifo_.size()) fifo_[fifo_count_++] = reg;
    if ((registers_[control / 2] & 0x30) == 0x10 && (offset == transfer_data || offset == control)) {
        for (unsigned i = 0; i < fifo_count_; ++i) write_halfword(fifo_[i]);
        fifo_count_ = 0;
    }
}

bool Ps1SpuPort::dma_request(bool to_sound_ram) const {
    return (registers_[control / 2] & 0x30) == (to_sound_ram ? 0x20 : 0x30);
}

void Ps1SpuPort::advance_address() {
    if ((registers_[control / 2] & 0x8040) == 0x8040 && (address_ / 4) == registers_[irq_address / 2])
        irq_ = true;
    address_ = (address_ + 1) & ram_mask;
}

void Ps1SpuPort::write_halfword(std::uint16_t value) {
    ram_[address_] = value;
    advance_address();
}

std::uint16_t Ps1SpuPort::read_halfword() {
    const auto value = ram_[address_];
    advance_address();
    return value;
}

std::uint32_t Ps1SpuPort::dma_read() {
    const auto low = read_halfword();
    return low | (std::uint32_t{read_halfword()} << 16);
}

void Ps1SpuPort::dma_write(std::uint32_t value) {
    write_halfword(static_cast<std::uint16_t>(value));
    write_halfword(static_cast<std::uint16_t>(value >> 16));
}

} // namespace rse::audio
