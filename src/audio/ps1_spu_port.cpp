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
constexpr std::array<int, 512> gaussian{
#include "ps1_gaussian.inc"
};
int signed_word(unsigned v) { return static_cast<std::int16_t>(v); }
int gain(int sample, int volume) { return static_cast<int>((std::int64_t{sample} * volume) >> 15); }
int fixed_volume(unsigned v) { return signed_word(v << 1); }
std::int16_t clip(int v) { return static_cast<std::int16_t>(std::clamp(v, -32768, 32767)); }
}

Ps1SpuPort::Ps1SpuPort() : ram_(ram_mask + 1) {
    reset();
}

void Ps1SpuPort::reset() {
    std::ranges::fill(ram_, std::uint16_t{});
    registers_ = {};
    fifo_count_ = address_ = 0;
    irq_ = false;
    voices_ = {};
    key_on_ = key_off_ = capture_position_ = reverb_position_ = 0;
    ended_ = 0xffffff;
    reverb_phase_ = false;
    wet_ = {};
}

std::uint16_t Ps1SpuPort::read(unsigned offset) const {
    if (offset == 0x19c || offset == 0x19e)
        return static_cast<std::uint16_t>(ended_ >> ((offset - 0x19c) * 8));
    if (offset == status) {
        const auto mode = registers_[control / 2] & 63;
        return static_cast<std::uint16_t>(mode | (irq_ ? 0x40 : 0)
            | (dma_request(true) ? 0x180 : 0) | (dma_request(false) ? 0x280 : 0));
    }
    return registers_[offset / 2];
}

void Ps1SpuPort::write(unsigned offset, std::uint16_t value, std::uint16_t mask) {
    if (offset == status || offset == 0x19c || offset == 0x19e) return;
    auto& reg = registers_[offset / 2];
    reg = (reg & ~mask) | (value & mask);
    if (offset < 0x180 && (offset & 15) == 12) voices_[offset / 16].level = reg & 0x7fff;
    if (offset == 0x188 || offset == 0x18a) key_on_ |= unsigned(value & mask) << ((offset - 0x188) * 8);
    if (offset == 0x18c || offset == 0x18e) key_off_ |= unsigned(value & mask) << ((offset - 0x18c) * 8);
    if (offset == 0x1a2) reverb_position_ = 0;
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
    check_irq(address_);
    address_ = (address_ + 1) & ram_mask;
}

void Ps1SpuPort::check_irq(unsigned address) {
    if ((registers_[control / 2] & 0x8040) == 0x8040 && address / 4 == registers_[irq_address / 2])
        irq_ = true;
}

void Ps1SpuPort::decode(Voice& voice, unsigned index) {
    for (unsigned i = 0; i < 3; ++i) voice.samples[i] = voice.samples[28 + i];
    const auto header = ram_[voice.address];
    voice.flags = header >> 8;
    if (voice.flags & 4) registers_[index * 8 + 7] = static_cast<std::uint16_t>(voice.address / 4);
    constexpr std::array positive{0, 60, 115, 98, 122};
    constexpr std::array negative{0, 0, -52, -55, -60};
    const auto raw_filter = (header >> 4) & 15;
    const auto filter = raw_filter < positive.size() ? raw_filter : 0;
    const unsigned shift = (header & 15) <= 12 ? header & 15 : 9;
    for (unsigned i = 0; i < 28; ++i) {
        const auto address = (voice.address + 1 + i / 4) & ram_mask;
        const auto nibble = (ram_[address] >> ((i % 4) * 4)) & 15;
        const auto raw = ((static_cast<int>(nibble ^ 8) - 8) * 4096) >> shift;
        const auto prediction = (voice.old * positive[filter] + voice.older * negative[filter] + 32) >> 6;
        voice.older = voice.old;
        voice.old = clip(raw + prediction);
        voice.samples[i + 3] = static_cast<std::int16_t>(voice.old);
    }
    check_irq(voice.address);
    check_irq((voice.address + 4) & ram_mask);
    voice.decoded = true;
}

void Ps1SpuPort::envelope(Voice& voice, unsigned index) {
    const unsigned low = registers_[index * 8 + 4], high = registers_[index * 8 + 5];
    unsigned rate = 0, hold = 127;
    bool down = false, exponential = false;
    switch (voice.phase) {
    case Phase::attack: rate = (low >> 8) & 127; exponential = (low & 0x8000) != 0; break;
    case Phase::decay: rate = ((low >> 4) & 15) * 4; down = exponential = true; hold = 127; break;
    case Phase::sustain: rate = (high >> 6) & 127; down = (high & 0x4000) != 0; exponential = (high & 0x8000) != 0; break;
    case Phase::release: rate = (high & 31) * 4; hold = 124; down = true; exponential = (high & 32) != 0; break;
    case Phase::off: return;
    }
    const int shift = static_cast<int>(rate / 4);
    int delta = 7 - static_cast<int>(rate & 3);
    if (down) delta = ~delta;
    delta *= 1 << std::max(0, 11 - shift);
    unsigned increment = 0x8000u >> std::max(0, shift - 11);
    if (exponential && down) delta = gain(delta, voice.level);
    if (exponential && !down && voice.level > 0x6000) {
        if (shift <= 10) delta >>= shift == 10 ? 1 : 2;
        if (shift >= 10) increment >>= shift == 10 ? 1 : 2;
    }
    if (rate != hold) increment = std::max(increment, 1u);
    voice.envelope_clock += increment;
    if (voice.envelope_clock < 0x8000) return;
    voice.envelope_clock = 0;
    voice.level = std::clamp(voice.level + delta, 0, 0x7fff);
    if (voice.phase == Phase::attack && voice.level == 0x7fff) voice.phase = Phase::decay;
    if (voice.phase == Phase::decay && voice.level < static_cast<int>(((low & 15) + 1) * 0x800))
        voice.phase = Phase::sustain;
    if (voice.phase == Phase::release && !voice.level) voice.phase = Phase::off;
}

int Ps1SpuPort::voice_sample(unsigned index, int previous) {
    auto& voice = voices_[index];
    const auto base = index * 8;
    const auto bit = 1u << index;
    if (key_off_ & bit && voice.phase != Phase::off) {
        voice.phase = Phase::release;
        voice.envelope_clock = 0;
    }
    if (key_on_ & bit) {
        voice = {};
        voice.address = (unsigned(registers_[base + 3]) * 4) & ~7u;
        voice.phase = Phase::attack;
        ended_ &= ~bit;
    }
    if (voice.phase == Phase::off) return 0;
    if (!voice.decoded) decode(voice, index);
    const auto i = (voice.pitch >> 4) & 255;
    const auto p = voice.pitch >> 12;
    const auto& s = voice.samples;
    const auto interpolated = static_cast<int>((std::int64_t{s[p]} * gaussian[255 - i]
        + std::int64_t{s[p + 1]} * gaussian[511 - i] + std::int64_t{s[p + 2]} * gaussian[256 + i]
        + std::int64_t{s[p + 3]} * gaussian[i]) >> 15);
    const int result = gain(interpolated, voice.level);
    envelope(voice, index);
    unsigned pitch = registers_[base + 2];
    if (index && (registers_[0x190 / 2 + index / 16] & (1u << (index % 16))))
        pitch = static_cast<unsigned>(gain(static_cast<int>(pitch), previous + 32768));
    voice.pitch += std::min(pitch, 0x4000u);
    if (voice.pitch >= 28 * 4096) {
        voice.pitch -= 28 * 4096;
        voice.address = (voice.address + 8) & ram_mask;
        voice.decoded = false;
        if (voice.flags & 1) {
            ended_ |= bit;
            voice.address = (unsigned(registers_[base + 7]) * 4) & ~7u;
            if (!(voice.flags & 2)) {
                voice.phase = Phase::off;
                voice.level = 0;
            }
        }
    }
    registers_[base + 6] = static_cast<std::uint16_t>(voice.level);
    return result;
}

void Ps1SpuPort::reverb(std::array<int, 2> send) {
    reverb_phase_ = !reverb_phase_;
    if (!reverb_phase_) return;
    const auto base = unsigned(registers_[0x1a2 / 2]) * 4;
    const auto size = ram_mask + 1 - base;
    const auto reg = [&](unsigned index) { return unsigned(registers_[0x1c0 / 2 + index]); };
    const auto address = [&](int offset) {
        auto wrapped = (static_cast<int>(reverb_position_) + offset) % static_cast<int>(size);
        if (wrapped < 0) wrapped += static_cast<int>(size);
        return base + static_cast<unsigned>(wrapped);
    };
    const auto read = [&](int offset) {
        const auto a = address(offset);
        check_irq(a);
        return signed_word(ram_[a]);
    };
    const auto write = [&](int offset, int value) {
        if (!(registers_[control / 2] & 0x80)) return;
        const auto a = address(offset);
        check_irq(a);
        ram_[a] = static_cast<std::uint16_t>(clip(value));
    };
    for (unsigned side = 0; side < 2; ++side) {
        const auto displacement = [&](unsigned index) { return static_cast<int>(reg(index) * 4); };
        const auto input = gain(clip(send[side]), signed_word(reg(30 + side)));
        const auto reflect = [&](unsigned destination, unsigned source) {
            const auto dest = displacement(destination);
            const int old = read(dest - 1);
            write(dest, old + gain(input + gain(read(displacement(source)), signed_word(reg(7))) - old,
                                    signed_word(reg(2))));
        };
        reflect(10 + side, 16 + side);
        reflect(18 + side, 24 + (side ^ 1));
        int value = gain(read(displacement(12 + side)), signed_word(reg(3)))
            + gain(read(displacement(14 + side)), signed_word(reg(4)))
            + gain(read(displacement(20 + side)), signed_word(reg(5)))
            + gain(read(displacement(22 + side)), signed_word(reg(6)));
        for (unsigned stage = 0; stage < 2; ++stage) {
            const int dest = displacement(26 + stage * 2 + side);
            const int delayed = read(dest - displacement(stage));
            const int factor = signed_word(reg(8 + stage));
            const int next = clip(value - gain(delayed, factor));
            write(dest, next);
            value = delayed + gain(next, factor);
        }
        wet_[side] = clip(gain(value, signed_word(registers_[0x184 / 2 + side])));
    }
    reverb_position_ = (reverb_position_ + 1) % size;
}

Ps1SpuPort::Stereo Ps1SpuPort::sample(Stereo cd) {
    const auto flags = registers_[control / 2];
    if (!(flags & 0x8000)) return {};
    std::array<int, 2> dry{}, send{};
    int previous = 0;
    for (unsigned i = 0; i < voices_.size(); ++i) {
        previous = voice_sample(i, previous);
        for (unsigned side = 0; side < 2; ++side) {
            const auto voice = gain(previous, fixed_volume(registers_[i * 8 + side]));
            if (flags & 0x4000) {
                dry[side] += voice;
                if (registers_[0x198 / 2 + i / 16] & (1u << (i % 16))) send[side] += voice;
            }
        }
        if (i == 1 || i == 3) {
            const auto a = (i == 1 ? 0x400u : 0x600u) + capture_position_;
            check_irq(a);
            ram_[a] = static_cast<std::uint16_t>(previous);
        }
    }
    key_on_ = key_off_ = 0;
    for (unsigned side = 0; side < 2; ++side) {
        const auto a = side * 0x200 + capture_position_;
        check_irq(a);
        ram_[a] = static_cast<std::uint16_t>(cd[side]);
        if (flags & 1) {
            const auto value = gain(cd[side], signed_word(registers_[0x1b0 / 2 + side]));
            dry[side] += value;
            if (flags & 4) send[side] += value;
        }
    }
    capture_position_ = (capture_position_ + 1) & 0x1ff;
    if ((flags & 0x80) || registers_[0x184 / 2] || registers_[0x186 / 2]) reverb(send);
    else wet_ = {};
    return {clip(gain(clip(dry[0] + wet_[0]), fixed_volume(registers_[0x180 / 2]))),
            clip(gain(clip(dry[1] + wet_[1]), fixed_volume(registers_[0x182 / 2])))};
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
