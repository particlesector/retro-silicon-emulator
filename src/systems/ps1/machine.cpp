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
constexpr std::uint32_t dma_address_mask = 0x00ffffff;
constexpr std::uint32_t dma_busy = 1u << 24;
constexpr std::uint32_t dma_trigger = 1u << 28;
constexpr std::uint32_t otc_enable = 1u << 27;
constexpr std::uint32_t otc_irq_enable = 1u << 22;
constexpr std::uint32_t otc_irq_flag = 1u << 30;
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

Machine::Machine(std::span<const std::uint8_t> rom)
    : ram_(ram_size), cpu_(*this) {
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
    interrupt_status_ = 0;
    interrupt_mask_ = 0;
    cache_control_ = 0;
    tick_ = 0;
    faulted_ = false;
    cpu_.reset();
}

void Machine::advance_to(Tick target) {
    if (target < tick_) throw std::invalid_argument("PS1 clock cannot run backwards");
    while (tick_ < target && !faulted_) {
        if (!clock_otc() && !cpu_.step()) {
            faulted_ = true;
            break;
        }
        ++tick_;
        clock_timers();
        cpu_.set_irq((interrupt_status_ & interrupt_mask_) != 0);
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
    if (address == cache_control_address) return cache_control_;
    switch (physical) {
    case irq_status_address: return interrupt_status_;
    case irq_mask_address: return interrupt_mask_;
    case dma_control_address: return dma_control_;
    case dma_interrupt_address: return dma_interrupt_;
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
    const auto mask = byte_mask(lanes);
    if (address == cache_control_address) {
        cache_control_ = merge(cache_control_, value, mask);
        return;
    }
    switch (physical) {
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
        dma_interrupt_ |= dma_bus_error;
    } else {
        const auto next = (otc_address_ - 4) & dma_address_mask;
        --otc_remaining_;
        write_le_word(ram_, otc_address_ & (ram_size - 1),
                      otc_remaining_ ? next : dma_address_mask, full_word);
        otc_address_ = next;
        if (!otc_remaining_ && (dma_interrupt_ & (dma_master_enable | otc_irq_enable))
                == (dma_master_enable | otc_irq_enable))
            dma_interrupt_ |= otc_irq_flag;
    }
    if (!otc_remaining_) {
        channel.control &= ~dma_busy;
        update_dma_irq();
    }
    return true;
}

void Machine::update_dma_irq() {
    const bool previous = (dma_interrupt_ & dma_master_flag) != 0;
    const bool asserted = (dma_interrupt_ & dma_bus_error)
        || ((dma_interrupt_ & dma_master_enable) && (dma_interrupt_ & dma_channel_flags));
    if (asserted && !previous) interrupt_status_ |= irq_dma;
    dma_interrupt_ = (dma_interrupt_ & ~dma_master_flag) | (asserted ? dma_master_flag : 0u);
}

void Machine::clock_timers() {
    for (unsigned index = 0; index < timers_.size(); ++index) {
        auto& timer = timers_[index];
        const auto sync_mode = (timer.mode >> 1) & 3u;
        const bool sync_enabled = (timer.mode & 1u) != 0;
        if (index < 2) {
            // No display-derived clock or blanking signal exists on the headless board.
            if ((timer.mode & 0x100u) || (sync_enabled && sync_mode >= 2)) continue;
        } else {
            if (sync_enabled && (sync_mode == 0 || sync_mode == 3)) continue;
            if ((timer.mode & 0x200u) && (tick_ % 8 != 0)) continue;
        }
        if (timer.clock()) interrupt_status_ |= 1u << (4 + index);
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
        return;
    case 8:
        target = static_cast<std::uint16_t>(merge(target, value, mask));
        return;
    default: throw cpu::R3000aBusError{};
    }
}

} // namespace rse::ps1
