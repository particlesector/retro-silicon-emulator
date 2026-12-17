// SPDX-License-Identifier: Apache-2.0
#include <rse/systems/ps1/machine.hpp>

#include <algorithm>
#include <stdexcept>

namespace rse::ps1 {
namespace {
constexpr std::uint32_t ram_window = 8 * 1024 * 1024;
constexpr std::uint32_t scratchpad_base = 0x1f800000;
constexpr std::uint32_t rom_base = 0x1fc00000;
constexpr std::uint32_t cache_control_address = 0xfffe0130;
constexpr std::uint32_t irq_status_address = 0x1f801070;
constexpr std::uint32_t irq_mask_address = 0x1f801074;
constexpr std::uint32_t dma_base = 0x1f801080;
constexpr std::uint32_t dma_control_address = 0x1f8010f0;
constexpr std::uint32_t dma_interrupt_address = 0x1f8010f4;
constexpr std::uint32_t timer_base = 0x1f801100;
constexpr std::uint32_t mem_control_base = 0x1f801000;
constexpr std::uint32_t ram_control_address = 0x1f801060;
constexpr std::uint32_t gp0 = 0x1f801810;
constexpr std::uint32_t gp1 = 0x1f801814;
constexpr std::uint32_t sio_data = 0x1f801040;
constexpr std::uint32_t sio_status = 0x1f801044;
constexpr std::uint32_t sio_mode_control = 0x1f801048;
constexpr std::uint32_t sio_reload = 0x1f80104c;
constexpr std::uint32_t cd_base = 0x1f801800;
constexpr std::uint32_t mdec_command = 0x1f801820;
constexpr std::uint32_t mdec_control = 0x1f801824;
constexpr std::uint32_t spu_base = 0x1f801c00;
constexpr std::uint32_t spu_end = 0x1f801e80;
constexpr std::uint32_t dma_address_mask = 0x00ffffff;
constexpr std::uint32_t dma_busy = 1u << 24;
constexpr std::uint32_t dma_trigger = 1u << 28;
constexpr std::uint32_t otc_enable = 1u << 27;
constexpr std::uint32_t gpu_dma_enable = 1u << 11;
constexpr std::uint32_t dma_master_enable = 1u << 23;
constexpr std::uint32_t dma_master_flag = 1u << 31;
constexpr std::uint32_t dma_channel_flags = 0x7f000000;
constexpr std::uint32_t dma_bus_error = 1u << 15;
constexpr std::uint32_t irq_dma = 1u << 3;
constexpr std::uint32_t irq_mask = 0x7ffu;
constexpr unsigned full_word = 15;

std::uint32_t physical_address(std::uint32_t address) {
    // KSEG0 and KSEG1 alias the same physical addresses. Scratchpad has no KSEG1 alias.
    if (address >= 0x80000000u && address < 0xc0000000u)
        return address & 0x1fffffffu;
    return address;
}

std::uint32_t read_le_word(std::span<const std::uint8_t> memory, std::size_t offset) {
    return std::uint32_t{memory[offset]} | (std::uint32_t{memory[offset + 1]} << 8)
        | (std::uint32_t{memory[offset + 2]} << 16) | (std::uint32_t{memory[offset + 3]} << 24);
}

void write_le_word(std::span<std::uint8_t> memory, std::size_t offset,
                   std::uint32_t value, unsigned lanes) {
    for (unsigned byte = 0; byte < 4; ++byte) {
        if (lanes & (1u << byte))
            memory[offset + byte] = static_cast<std::uint8_t>(value >> (byte * 8));
    }
}

std::uint32_t byte_mask(unsigned lanes) {
    std::uint32_t mask = 0;
    for (unsigned byte = 0; byte < 4; ++byte) {
        if (lanes & (1u << byte))
            mask |= 0xffu << (8 * byte);
    }
    return mask;
}

std::uint32_t merge(std::uint32_t old, std::uint32_t value, std::uint32_t mask) {
    return (old & ~mask) | (value & mask);
}
}

Machine::Machine(std::span<const std::uint8_t> rom, media::Ps1Disc* disc)
    : ram_(ram_size), cdrom_(disc), cpu_(*this) {
    if (rom.size() != rom_size) throw std::invalid_argument("PS1 reset ROM must be 512 KiB");
    rom_.assign(rom.begin(), rom.end());
    reset();
}

void Machine::reset() {
    std::fill(ram_.begin(), ram_.end(), std::uint8_t{0});
    scratchpad_.fill(0);
    timers_ = {};
    dma_ = {};
    dma_.back().control = 2;
    dma_control_ = 0x07654321;
    dma_interrupt_ = 0;
    otc_address_ = 0;
    otc_remaining_ = 0;
    gpu_dma_ = {};
    device_dma_ = {};
    interrupt_status_ = 0;
    interrupt_mask_ = 0;
    memory_control_ = {0x1f000000, 0x1f802000, 0, 0, 0, 0, 0, 0, 0};
    ram_control_ = 0x0b88;
    tick_ = 0;
    faulted_ = false;
    gpu_.reset();
    gpu_irq_ = false;
    sio0_.reset();
    sio0_irq_ = false;
    cdrom_.reset();
    mdec_.reset();
    cd_irq_ = false;
    spu_.reset();
    spu_irq_ = false;
    cpu_.reset();
}

void Machine::advance_to(Tick target) {
    if (target < tick_) throw std::invalid_argument("PS1 clock cannot run backwards");
    while (tick_ < target && !faulted_) {
        if (!clock_dma() && !cpu_.step()) {
            faulted_ = true;
            break;
        }
        ++tick_;
        const auto signals = gpu_.clock();
        if (signals.vblank_started) interrupt_status_ |= 1;
        const bool gpu_irq = gpu_.irq();
        if (gpu_irq && !gpu_irq_) interrupt_status_ |= 2;
        gpu_irq_ = gpu_irq;
        sio0_.clock();
        const bool sio_irq = sio0_.irq();
        if (sio_irq && !sio0_irq_) interrupt_status_ |= 1u << 7;
        sio0_irq_ = sio_irq;
        cdrom_.clock();
        mdec_.clock();
        const bool sample_due = tick_ % 768 == 0;
        audio::Ps1SpuPort::Stereo pcm{};
        if (sample_due) pcm = spu_.sample(cdrom_.audio_sample());
        const bool cd_irq = cdrom_.irq();
        if (cd_irq && !cd_irq_) interrupt_status_ |= 1u << 2;
        cd_irq_ = cd_irq;
        const bool spu_irq = spu_.irq();
        if (spu_irq && !spu_irq_) interrupt_status_ |= 1u << 9;
        spu_irq_ = spu_irq;
        clock_timers(signals);
        cpu_.set_irq((interrupt_status_ & interrupt_mask_) != 0);
        if (sample_due && audio_sink_) audio_sink_(tick_, pcm);
    }
}

std::uint32_t Machine::fetch_word(std::uint32_t address) {
    const auto physical = physical_address(address);
    if (physical < ram_window) return read_le_word(ram_, physical & (ram_size - 1));
    if (physical >= rom_base && physical < rom_base + rom_size)
        return read_le_word(rom_, physical - rom_base);
    throw cpu::R3000aBusError{};
}

std::uint32_t Machine::read_word(std::uint32_t address, unsigned lanes) {
    const auto physical = physical_address(address);
    if (physical < ram_window || (physical >= rom_base && physical < rom_base + rom_size))
        return fetch_word(address);
    if (physical >= scratchpad_base && physical < scratchpad_base + scratchpad_.size()
        && address < 0xa0000000u)
        return read_le_word(scratchpad_, physical - scratchpad_base);
    if (address == cache_control_address) return cpu_.cache_control();
    if (physical >= mem_control_base && physical <= mem_control_base + 0x20)
        return memory_control_[(physical - mem_control_base) / 4];
    if (physical >= 0x1f000000 && physical < scratchpad_base) return 0xffffffff;
    if (physical >= 0x1f802000 && physical < 0x1f804000) return 0xffffffff;
    if (physical >= spu_base && physical < spu_end) {
        const auto offset = physical - spu_base;
        return spu_.read(offset) | (std::uint32_t{spu_.read(offset + 2)} << 16);
    }
    switch (physical) {
    case cd_base: {
        std::uint32_t result = 0;
        for (unsigned byte = 0; byte < 4; ++byte) {
            if (lanes & (1u << byte)) result |= std::uint32_t{cdrom_.read(byte)} << (8 * byte);
        }
        return result;
    }
    case ram_control_address: return ram_control_;
    case irq_status_address: return interrupt_status_;
    case irq_mask_address: return interrupt_mask_;
    case dma_control_address: return dma_control_;
    case dma_interrupt_address: return dma_interrupt_;
    case gp0: return gpu_.read_gp0();
    case gp1: return gpu_.status();
    case mdec_command: return mdec_.read_data();
    case mdec_control: return mdec_.status();
    case sio_data: return sio0_.read_data();
    case sio_status: return sio0_.status();
    case sio_mode_control: return sio0_.mode() | (std::uint32_t{sio0_.control()} << 16);
    case sio_reload: return std::uint32_t{sio0_.reload()} << 16;
    default: break;
    }
    if (physical >= dma_base && physical < dma_control_address) {
        const auto offset = physical - dma_base;
        const auto& channel = dma_[offset / 16];
        switch (offset % 16) {
        case 0: return channel.address;
        case 4: return channel.block;
        case 8: case 12: return channel.control;
        default: throw cpu::R3000aBusError{};
        }
    }
    if (physical >= timer_base && physical < timer_base + 0x30) {
        const auto offset = physical - timer_base;
        return timers_[offset / 16].read(offset % 16, lanes);
    }
    throw cpu::R3000aBusError{};
}

void Machine::write_word(std::uint32_t address, std::uint32_t value, unsigned lanes) {
    const auto physical = physical_address(address);
    if (physical < ram_window) {
        write_le_word(ram_, physical & (ram_size - 1), value, lanes);
        return;
    }
    if (physical >= scratchpad_base && physical < scratchpad_base + scratchpad_.size()
        && address < 0xa0000000u) {
        write_le_word(scratchpad_, physical - scratchpad_base, value, lanes);
        return;
    }
    if (physical >= rom_base && physical < rom_base + rom_size) return;
    if (physical >= 0x1f802000 && physical < 0x1f804000) return;
    const auto mask = byte_mask(lanes);
    if (address == cache_control_address) {
        cpu_.set_cache_control(merge(cpu_.cache_control(), value, mask));
        return;
    }
    if (physical >= mem_control_base && physical <= mem_control_base + 0x20) {
        const auto index = (physical - mem_control_base) / 4;
        const auto writable = index < 2 ? 0x00ffffffu : 0xffffffffu;
        memory_control_[index] = merge(memory_control_[index], value, mask & writable);
        return;
    }
    if (physical >= spu_base && physical < spu_end) {
        const auto offset = physical - spu_base;
        if (lanes & 3) spu_.write(offset, static_cast<std::uint16_t>(value), static_cast<std::uint16_t>(mask));
        if (lanes & 12) spu_.write(offset + 2, static_cast<std::uint16_t>(value >> 16), static_cast<std::uint16_t>(mask >> 16));
        return;
    }
    switch (physical) {
    case cd_base:
        for (unsigned byte = 0; byte < 4; ++byte) {
            if (lanes & (1u << byte)) cdrom_.write(byte, static_cast<std::uint8_t>(value >> (8 * byte)));
        }
        return;
    case ram_control_address:
        ram_control_ = merge(ram_control_, value, mask);
        return;
    case irq_status_address:
        interrupt_status_ &= value | ~mask;
        return;
    case irq_mask_address:
        interrupt_mask_ = merge(interrupt_mask_, value, mask & irq_mask);
        return;
    case dma_control_address:
        dma_control_ = merge(dma_control_, value, mask);
        return;
    case dma_interrupt_address:
        dma_interrupt_ = merge(dma_interrupt_, value, mask & 0x00ff807fu);
        dma_interrupt_ &= ~(value & mask & dma_channel_flags);
        update_dma_irq();
        return;
    case gp0:
        if (lanes == full_word) gpu_.write_gp0(value);
        return;
    case gp1:
        if (lanes == full_word) gpu_.write_gp1(value);
        return;
    case mdec_command:
        if (lanes == full_word) mdec_.write_command(value);
        return;
    case mdec_control:
        if (lanes == full_word) mdec_.write_control(value);
        return;
    case sio_data:
        if (lanes & 1) sio0_.write_data(static_cast<std::uint8_t>(value));
        return;
    case sio_status: return;
    case sio_mode_control:
        if (lanes & 3) sio0_.write_mode(static_cast<std::uint16_t>(merge(sio0_.mode(), value, mask)));
        if (lanes & 12) sio0_.write_control(static_cast<std::uint16_t>(merge(sio0_.control(), value >> 16, mask >> 16)));
        return;
    case sio_reload:
        if (lanes & 12) sio0_.write_reload(static_cast<std::uint16_t>(merge(sio0_.reload(), value >> 16, mask >> 16)));
        return;
    default: break;
    }
    if (physical >= dma_base && physical < dma_control_address) {
        const auto offset = physical - dma_base;
        const auto index = offset / 16;
        auto& channel = dma_[index];
        switch (offset % 16) {
        case 0:
            channel.address = merge(channel.address, value, mask & dma_address_mask);
            return;
        case 4:
            channel.block = merge(channel.block, value, mask);
            return;
        case 8: case 12:
            if (index == 6) {
                channel.control = merge(channel.control, value, mask & 0x51000000u);
                if (!(channel.control & dma_busy)) otc_remaining_ = 0;
            } else {
                channel.control = merge(channel.control, value, mask & 0x71770703u);
                if (index == 2 && !(channel.control & dma_busy)) gpu_dma_ = {};
                if (index < device_dma_.size() && !(channel.control & dma_busy)) device_dma_[index] = {};
            }
            return;
        default: throw cpu::R3000aBusError{};
        }
    }
    if (physical >= timer_base && physical < timer_base + 0x30) {
        const auto offset = physical - timer_base;
        timers_[offset / 16].write(offset % 16, value, mask);
        return;
    }
    throw cpu::R3000aBusError{};
}

bool Machine::clock_otc() {
    auto& channel = dma_.back();
    if (!(dma_control_ & otc_enable) || !(channel.control & dma_busy)) return false;
    if (!otc_remaining_) {
        if (!(channel.control & dma_trigger)) return false;
        channel.control &= ~dma_trigger;
        otc_address_ = channel.address & ~3u;
        otc_remaining_ = channel.block & 0xffffu;
        if (!otc_remaining_) otc_remaining_ = 0x10000;
    }

    if (otc_address_ >= ram_window) {
        otc_remaining_ = 0;
        finish_dma(6, true);
    } else {
        const auto next = (otc_address_ - 4) & dma_address_mask;
        --otc_remaining_;
        write_le_word(ram_, otc_address_ & (ram_size - 1),
                      otc_remaining_ ? next : dma_address_mask, full_word);
        otc_address_ = next;
        if (!otc_remaining_) finish_dma(6, false);
    }
    return true;
}

bool Machine::clock_dma() {
    unsigned ready = 0;
    constexpr std::array<unsigned, 6> channels{6, 4, 3, 2, 1, 0};
    for (const auto channel : channels) {
        if ((dma_control_ & (8u << (channel * 4))) && (dma_[channel].control & dma_busy))
            ready |= 1u << channel;
    }
    while (ready) {
        unsigned best = 0, priority = 8;
        for (const auto channel : channels) {
            const auto configured = (dma_control_ >> (channel * 4)) & 7;
            if ((ready & (1u << channel)) && configured < priority) {
                best = channel;
                priority = configured;
            }
        }
        ready &= ~(1u << best);
        const bool granted = best == 6 ? clock_otc() : (best == 2 ? clock_gpu_dma() : clock_device_dma(best));
        if (granted) return true;
    }
    return false;
}

bool Machine::clock_gpu_dma() {
    auto& channel = dma_[2];
    if (!(dma_control_ & gpu_dma_enable) || !(channel.control & dma_busy)) return false;
    const auto sync = (channel.control >> 9) & 3u;
    const bool from_ram = (channel.control & 1u) != 0;
    if (sync == 3 || (sync == 2 && !from_ram)) return false;
    if (!gpu_dma_.active) {
        if (!gpu_.dma_request() && !(sync == 0 && (channel.control & dma_trigger))) return false;
        channel.control &= ~dma_trigger;
        gpu_dma_.active = true;
        gpu_dma_.address = channel.address & ~3u;
        gpu_dma_.blocks = sync == 1 ? ((channel.block >> 16) ? channel.block >> 16 : 0x10000u) : 1u;
        if (sync != 2) {
            gpu_dma_.words = channel.block & 0xffff;
            if (!gpu_dma_.words) gpu_dma_.words = 0x10000;
        }
    }
    if (sync != 0 && !gpu_.dma_request()) return false;
    auto& transfer = gpu_dma_;
    if (transfer.address >= ram_window) {
        finish_dma(2, true);
        transfer = {};
        return true;
    }
    const auto offset = transfer.address & (ram_size - 1);
    if (sync == 2 && !transfer.words) {
        const auto header = read_le_word(ram_, offset);
        transfer.words = header >> 24;
        transfer.next = header & dma_address_mask;
        channel.address = transfer.address;
        transfer.address = (transfer.address + 4) & dma_address_mask;
    } else {
        if (from_ram) gpu_.write_gp0(read_le_word(ram_, offset));
        else write_le_word(ram_, offset, gpu_.read_gp0(), full_word);
        const bool decrement = sync != 2 && (channel.control & 2);
        transfer.address = (decrement ? transfer.address - 4 : transfer.address + 4) & dma_address_mask;
        --transfer.words;
    }
    if (transfer.words) return true;
    if (sync == 2) {
        channel.address = transfer.next;
        if (transfer.next != dma_address_mask) {
            transfer.address = transfer.next & ~3u;
            return true;
        }
    } else if (sync == 1) {
        channel.address = transfer.address;
        --transfer.blocks;
        channel.block = (channel.block & 0xffff) | ((transfer.blocks & 0xffff) << 16);
        if (transfer.blocks) {
            transfer.words = channel.block & 0xffff;
            if (!transfer.words) transfer.words = 0x10000;
            return true;
        }
    }
    finish_dma(2, false);
    transfer = {};
    return true;
}

bool Machine::clock_device_dma(unsigned index) {
    auto& channel = dma_[index];
    auto& transfer = device_dma_[index];
    const auto sync = (channel.control >> 9) & 3u;
    const bool from_ram = (channel.control & 1u) != 0;
    const bool forced = sync == 0 && (transfer.blocks || (channel.control & dma_trigger));
    if (sync >= 2 || (index != 4 && (from_ram != (index == 0)))) return false;
    const bool request = index == 0 ? mdec_.dma_in() : index == 1 ? mdec_.dma_out()
        : index == 3 ? cdrom_.dma_request() : spu_.dma_request(from_ram);
    if (!request && !(forced && (index == 4 || (index == 3 && transfer.blocks)))) return false;
    if (transfer.wait) {
        --transfer.wait;
        return true;
    }
    if (!transfer.blocks) {
        channel.control &= ~dma_trigger;
        transfer.address = channel.address & ~3u;
        transfer.blocks = sync == 1 ? ((channel.block >> 16) ? channel.block >> 16 : 0x10000u) : 1u;
        transfer.words = channel.block & 0xffff;
        if (!transfer.words) transfer.words = 0x10000;
    }
    if (transfer.address >= ram_window) {
        finish_dma(index, true);
        transfer = {};
        return true;
    }
    const auto offset = transfer.address & (ram_size - 1);
    if (from_ram) {
        const auto word = read_le_word(ram_, offset);
        if (index == 0) mdec_.write_command(word);
        else spu_.dma_write(word);
    } else {
        const auto word = index == 1 ? mdec_.read_data() : index == 3 ? cdrom_.dma_read() : spu_.dma_read();
        write_le_word(ram_, offset, word, full_word);
    }
    transfer.address = ((channel.control & 2) ? transfer.address - 4 : transfer.address + 4) & dma_address_mask;
    if (!--transfer.words) {
        --transfer.blocks;
        if (sync == 1) {
            channel.address = transfer.address;
            channel.block = (channel.block & 0xffff) | ((transfer.blocks & 0xffff) << 16);
        }
        if (!transfer.blocks) {
            finish_dma(index, false);
            return true;
        }
        transfer.words = channel.block & 0xffff;
        if (!transfer.words) transfer.words = 0x10000;
    }
    transfer.wait = index == 4 ? 3 : index == 3 ? 23 : 0;
    return true;
}

void Machine::finish_dma(unsigned channel, bool bus_error) {
    dma_[channel].control &= ~dma_busy;
    const auto enable = dma_master_enable | (1u << (16 + channel));
    if (bus_error) dma_interrupt_ |= dma_bus_error;
    else if ((dma_interrupt_ & enable) == enable) dma_interrupt_ |= 1u << (24 + channel);
    update_dma_irq();
}

void Machine::update_dma_irq() {
    const bool previous = (dma_interrupt_ & dma_master_flag) != 0;
    const bool asserted = (dma_interrupt_ & dma_bus_error)
        || ((dma_interrupt_ & dma_master_enable) && (dma_interrupt_ & dma_channel_flags));
    if (asserted && !previous) interrupt_status_ |= irq_dma;
    dma_interrupt_ = (dma_interrupt_ & ~dma_master_flag) | (asserted ? dma_master_flag : 0u);
}

void Machine::clock_timers(const video::Ps1Gpu::Signals& signals) {
    for (unsigned index = 0; index < timers_.size(); ++index) {
        auto& timer = timers_[index];
        const auto sync_mode = (timer.mode >> 1) & 3u;
        const bool sync_enabled = (timer.mode & 1u) != 0;
        unsigned clocks = 1;
        if (index < 2) {
            const bool blank = index == 0 ? signals.hblank : signals.vblank;
            const bool entered = index == 0 ? signals.hblank_started : signals.vblank_started;
            if (sync_enabled) {
                if (sync_mode == 3 && entered) timer.released = true;
                if (sync_mode == 3 && !timer.released) continue;
                if (sync_mode == 0 && blank) continue;
                if (sync_mode == 2 && !blank) continue;
                if (entered && (sync_mode == 1 || sync_mode == 2)) {
                    timer.counter = 0;
                    timer.reset_at_next_clock = false;
                }
            }
            if (timer.mode & 0x100u) clocks = index == 0 ? signals.dots : unsigned(signals.hblank_started);
        } else {
            if (sync_enabled && (sync_mode == 0 || sync_mode == 3)) continue;
            if ((timer.mode & 0x200u) && (tick_ % 8 != 0)) continue;
        }
        for (unsigned clock = 0; clock < clocks; ++clock) {
            if (timer.clock()) interrupt_status_ |= 1u << (4 + index);
        }
    }
}

bool Machine::Timer::clock() {
    constexpr std::uint16_t inactive = 0x400;
    constexpr std::uint16_t reached_target = 0x800;
    constexpr std::uint16_t reached_max = 0x1000;
    if (!(mode & 0x80u)) mode |= inactive;
    if (reset_at_next_clock) {
        counter = 0;
        hold = 1;
        reset_at_next_clock = false;
        return false;
    }
    if (hold) {
        --hold;
        return false;
    }
    ++counter;
    const bool match = counter == target;
    const bool max = counter == 0xffff;
    if (match) {
        mode |= reached_target;
        reset_at_next_clock = (mode & 8u) != 0;
    }
    if (max) mode |= reached_max;
    const bool event = (match && (mode & 0x10u)) || (max && (mode & 0x20u));
    if (!event || (fired && !(mode & 0x40u))) return false;
    fired = true;
    mode ^= inactive;
    return !(mode & inactive);
}

std::uint32_t Machine::Timer::read(unsigned offset, unsigned lanes) {
    switch (offset) {
    case 0: return counter;
    case 4: {
        const auto value = mode;
        if (lanes & 3u) mode &= ~0x1800u;
        return value;
    }
    case 8: return target;
    default: throw cpu::R3000aBusError{};
    }
}

void Machine::Timer::write(unsigned offset, std::uint32_t value, std::uint32_t mask) {
    if (!(mask & 0xffffu)) return;
    switch (offset) {
    case 0:
        counter = static_cast<std::uint16_t>(merge(counter, value, mask));
        hold = 2;
        reset_at_next_clock = false;
        return;
    case 4:
        mode = static_cast<std::uint16_t>(merge(mode, value, mask) & 0x3ffu) | 0x400u;
        counter = 0;
        hold = 2;
        reset_at_next_clock = false;
        fired = false;
        released = false;
        return;
    case 8:
        target = static_cast<std::uint16_t>(merge(target, value, mask));
        return;
    default: throw cpu::R3000aBusError{};
    }
}

} // namespace rse::ps1
