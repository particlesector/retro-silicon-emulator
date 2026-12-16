// SPDX-License-Identifier: Apache-2.0
#include <rse/systems/ps1/machine.hpp>

#include <algorithm>
#include <initializer_list>
#include <iostream>
#include <stdexcept>

namespace {
using rse::ps1::Machine;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

constexpr std::uint32_t imm(unsigned op, unsigned rs, unsigned rt, unsigned value) {
    return (op << 26) | (rs << 21) | (rt << 16) | (value & 0xffffu);
}

constexpr auto lui(unsigned rt, unsigned value) { return imm(15, 0, rt, value); }
constexpr auto ori(unsigned rt, unsigned rs, unsigned value) { return imm(13, rs, rt, value); }
constexpr auto addiu(unsigned rt, unsigned rs, unsigned value) { return imm(9, rs, rt, value); }
constexpr auto lw(unsigned rt, unsigned rs, unsigned offset) { return imm(35, rs, rt, offset); }
constexpr auto sw(unsigned rt, unsigned rs, unsigned offset) { return imm(43, rs, rt, offset); }
constexpr auto mfc0(unsigned rt, unsigned rd) { return imm(16, 0, rt, rd << 11); }
constexpr auto mtc0(unsigned rt, unsigned rd) { return imm(16, 4, rt, rd << 11); }
constexpr auto jr(unsigned rs) { return (rs << 21) | 8u; }
constexpr auto rfe = 0x42000010u;
constexpr auto nop = 0u;

struct Rom {
    std::vector<std::uint8_t> bytes = std::vector<std::uint8_t>(Machine::rom_size);

    void put(unsigned offset, std::initializer_list<std::uint32_t> instructions) {
        for (auto instruction : instructions) {
            for (unsigned byte = 0; byte < 4; ++byte)
                bytes.at(offset++) = static_cast<std::uint8_t>(instruction >> (8 * byte));
        }
    }
};

std::uint32_t word(std::span<const std::uint8_t> memory, unsigned offset) {
    return std::uint32_t{memory[offset]} | (std::uint32_t{memory[offset + 1]} << 8)
        | (std::uint32_t{memory[offset + 2]} << 16) | (std::uint32_t{memory[offset + 3]} << 24);
}

void same_state(const Machine& whole, const Machine& split) {
    check(!whole.faulted() && !split.faulted(), "unexpected machine fault");
    check(whole.tick() == split.tick() && whole.cpu_state() == split.cpu_state(), "CPU depends on step size");
    check(std::ranges::equal(whole.ram(), split.ram()), "RAM depends on step size");
    check(std::ranges::equal(whole.scratchpad(), split.scratchpad()), "scratchpad depends on step size");
}

void memory_map() {
    Rom rom;
    rom.put(0, {
        lui(8, 0x8000), lui(9, 0xa020), lui(10, 0x9f80),
        lui(1, 0x7654), ori(1, 1, 0x3210), sw(1, 8, 0x40),
        addiu(1, 0, 0x765), sw(1, 10, 0), lw(2, 9, 0x40), lw(3, 10, 0),
        addiu(4, 0, 0x00ab), imm(40, 8, 4, 0x41), imm(37, 8, 5, 0x40), nop,
        lui(11, 0xbf80), lw(6, 11, 0), // no uncached scratchpad alias
    });
    Machine machine(rom.bytes);
    check(machine.tick() == 0 && machine.cpu_state().pc == 0xbfc00000, "incorrect reset state");
    machine.advance_to(14);
    check(machine.cpu_state().gpr[2] == 0x76543210, "RAM aliases do not agree");
    check(machine.cpu_state().gpr[3] == 0x765, "scratchpad readback failed");
    check(machine.cpu_state().gpr[5] == 0xab10, "byte store damaged adjacent lanes");
    check(word(machine.ram(), 0x40) == 0x7654ab10 && word(machine.scratchpad(), 0) == 0x765,
          "memory markers did not reach the correct devices");
    machine.advance_to(16);
    check(machine.cpu_state().cause == 7u << 2, "uncached scratchpad access did not raise DBE");
    machine.reset();
    check(machine.tick() == 0 && word(machine.ram(), 0x40) == 0
          && word(machine.scratchpad(), 0) == 0, "machine reset retained old memory");
    machine.advance_to(14);
    check(machine.cpu_state().gpr[2] == 0x76543210, "reset did not preserve ROM");
}

void timer_interrupt() {
    Rom rom;
    rom.put(0, {
        lui(8, 0xbf80), addiu(1, 0, 3), sw(1, 8, 0x1128),
        addiu(1, 0, 0x18), sw(1, 8, 0x1124), nop, nop, nop, lw(2, 8, 0x1070),
        lw(3, 8, 0x1070), addiu(1, 0, 0x40), sw(1, 8, 0x1074),
        lui(1, 0x40), ori(1, 1, 0x401), mtc0(1, 12), addiu(5, 0, 0x55),
        lw(6, 8, 0x1070), nop,
    });
    rom.put(0x180, {mfc0(26, 14), sw(0, 8, 0x1070), jr(26), rfe});
    Machine whole(rom.bytes);
    Machine split(rom.bytes);
    split.advance_to(12);
    check(split.cpu_state().gpr[2] == 0 && split.cpu_state().gpr[3] == 0x40,
          "masked timer event latched at the wrong tick");
    split.advance_to(16);
    check(split.cpu_state().pc == 0xbfc00180 && split.cpu_state().epc == 0xbfc0003c
          && split.cpu_state().cause == 0x400, "timer IRQ did not reach COP0");
    for (unsigned tick = 17; tick <= 23; ++tick) split.advance_to(tick);
    whole.advance_to(23);
    check(whole.cpu_state().gpr[5] == 0x55 && whole.cpu_state().gpr[6] == 0,
          "timer acknowledgement or exception return failed");
    same_state(whole, split);
}

void ordering_table() {
    Rom rom;
    rom.put(0, {
        lui(8, 0xbf80), addiu(1, 0, 8), sw(1, 8, 0x1074),
        addiu(1, 0, 0x108), sw(1, 8, 0x10e0),
        addiu(1, 0, 3), sw(1, 8, 0x10e4), lui(1, 0x00c0), sw(1, 8, 0x10f4),
        lui(1, 0x1100), sw(1, 8, 0x10e8), lui(1, 0x0f65), ori(1, 1, 0x4321),
        sw(1, 8, 0x10f0), lw(2, 8, 0x10e8), lw(3, 8, 0x10f4), lw(4, 8, 0x1070),
        lui(1, 0x40c0), sw(1, 8, 0x10f4), sw(0, 8, 0x1070),
        lw(5, 8, 0x10f4), lw(6, 8, 0x1070), nop,
    });
    Machine whole(rom.bytes);
    Machine split(rom.bytes);
    split.advance_to(14);
    check(word(split.ram(), 0x108) == 0, "disabled or ungranted OTC wrote to RAM");
    split.advance_to(15);
    check(word(split.ram(), 0x108) == 0x104 && word(split.ram(), 0x104) == 0,
          "first OTC grant wrote out of order");
    check(split.cpu_state().pc == 0xbfc00038, "CPU retired while OTC owned RAM");
    split.advance_to(16);
    check(word(split.ram(), 0x104) == 0x100 && word(split.ram(), 0x100) == 0,
          "second OTC grant wrote out of order");
    check((split.cpu_state().cause & 0x400) == 0, "DMA asserted IRQ before completion");
    split.advance_to(17);
    check(word(split.ram(), 0x100) == 0x00ffffff, "OTC did not terminate the chain");
    check((split.cpu_state().cause & 0x400) != 0, "DMA IRQ did not reach COP0");
    split.advance_to(26);
    whole.advance_to(26);
    check(whole.cpu_state().gpr[2] == 2 && whole.cpu_state().gpr[3] == 0xc0c00000
          && whole.cpu_state().gpr[4] == 8, "OTC completion flags were incorrect");
    check(whole.cpu_state().gpr[5] == 0x00c00000 && whole.cpu_state().gpr[6] == 0,
          "DMA interrupt acknowledgement failed");
    same_state(whole, split);
}

void dma_error_and_retry() {
    Rom rom;
    rom.put(0, {
        lui(8, 0xbf80), lui(1, 0x0f65), ori(1, 1, 0x4321), sw(1, 8, 0x10f0),
        lui(1, 0x0080), sw(1, 8, 0x10e0), addiu(1, 0, 1), sw(1, 8, 0x10e4),
        lui(2, 0x1100), sw(2, 8, 0x10e8), lw(3, 8, 0x10f4), lw(4, 8, 0x1070),
        sw(0, 8, 0x10f4), sw(0, 8, 0x1070), sw(0, 8, 0x10e0),
        sw(2, 8, 0x10e8), lw(5, 8, 0x10f4), lw(6, 8, 0x1070), nop,
    });
    Machine machine(rom.bytes);
    machine.advance_to(11);
    check(word(machine.ram(), 0) == 0, "out-of-window DMA wrapped into RAM");
    machine.advance_to(21);
    check(machine.cpu_state().gpr[3] == 0x80008000 && machine.cpu_state().gpr[4] == 8,
          "DMA bus error did not force the master IRQ");
    check(word(machine.ram(), 0) == 0x00ffffff && machine.cpu_state().gpr[5] == 0
          && machine.cpu_state().gpr[6] == 0, "DMA retry did not complete with IRQ masked");
    machine.reset();
    machine.advance_to(10);
    machine.reset(); // Cancel the armed transfer before its first grant.
    machine.advance_to(9);
    check(word(machine.ram(), 0) == 0 && (machine.cpu_state().cause & 0x400) == 0,
          "reset retained armed DMA or its interrupt");
}

void unaligned_store_and_timer_flags() {
    Rom rom;
    rom.put(0, {
        lui(8, 0xbf80), lui(1, 0x4433), ori(1, 1, 0x2211),
        imm(0x2a, 0, 1, 4), imm(0x2e, 0, 1, 1), // swl/swr unaligned at RAM + 1
        addiu(1, 0, 1), sw(1, 8, 0x1108), addiu(1, 0, 8), sw(1, 8, 0x1104),
        nop, nop, lw(2, 8, 0x1104), lw(3, 8, 0x1104), nop,
    });
    Machine machine(rom.bytes);
    machine.advance_to(14);
    check(word(machine.ram(), 0) == 0x33221100 && word(machine.ram(), 4) == 0x44,
          "unaligned store pair wrote incorrect byte lanes");
    check(machine.cpu_state().gpr[2] == 0x0c08 && machine.cpu_state().gpr[3] == 0x0408,
          "timer target flag was not cleared on mode read");
}

void unsupported_operation_is_bounded() {
    Rom rom;
    rom.put(0, {lui(1, 0x4040), mtc0(1, 12), 0x4a000001}); // Enable COP2 then execute RTPS.
    Machine machine(rom.bytes);
    machine.advance_to(100);
    check(machine.faulted() && machine.tick() == 2 && machine.cpu_state().pc == 0xbfc00008,
          "unimplemented COP2 operation did not stop at its instruction boundary");
    machine.advance_to(100);
    check(machine.tick() == 2, "faulted machine advanced");
    machine.reset();
    check(!machine.faulted() && machine.tick() == 0, "reset did not clear machine fault");
}
}

int main() {
    try {
        memory_map();
        timer_interrupt();
        ordering_table();
        dma_error_and_retry();
        unaligned_store_and_timer_flags();
        unsupported_operation_is_bounded();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
