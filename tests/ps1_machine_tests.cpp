// SPDX-License-Identifier: Apache-2.0
#include <rse/systems/ps1/machine.hpp>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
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
constexpr auto jalr(unsigned rs) { return (rs << 21) | (31u << 11) | 9u; }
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

void gpu_dma_order() {
    Rom rom;
    rom.put(0, {
        lui(8, 0xbf80), addiu(9, 0, 0x100),
        lui(1, 0x03ff), ori(1, 1, 0xffff), sw(1, 9, 0),
        lui(1, 0x0200), ori(1, 1, 0x00ff), sw(1, 9, 4), sw(0, 9, 8),
        lui(1, 1), ori(1, 1, 16), sw(1, 9, 12),
        lui(1, 0x0400), ori(1, 1, 2), sw(1, 8, 0x1814),
        lui(1, 0x0765), ori(1, 1, 0x4b21), sw(1, 8, 0x10f0), sw(9, 8, 0x10a0),
        lui(1, 0x0100), ori(1, 1, 0x0401), sw(1, 8, 0x10a8),
        lw(2, 8, 0x10a0), lw(3, 8, 0x10a8),
        lui(1, 0x0400), ori(1, 1, 3), sw(1, 8, 0x1814),
        lui(1, 0xc000), sw(1, 8, 0x1810), sw(0, 8, 0x1810),
        lui(1, 1), ori(1, 1, 2), sw(1, 8, 0x1810),
        addiu(9, 9, 32), sw(9, 8, 0x10a0),
        lui(1, 1), ori(1, 1, 1), sw(1, 8, 0x10a4),
        lui(1, 0x0100), ori(1, 1, 0x0200), sw(1, 8, 0x10a8),
        lw(4, 8, 0x10a4), nop,
    });
    Machine whole(rom.bytes);
    Machine split(rom.bytes);
    split.advance_to(25);
    check(split.gpu().vram()[0] == 0 && split.cpu_state().pc == 0xbfc00058,
          "linked-list GPU packet executed before its final word");
    split.advance_to(26);
    check(split.gpu().vram()[15] == 31 && split.gpu().vram()[16] == 0,
          "linked-list GPU fill omitted or exceeded packet bounds");
    split.advance_to(49);
    whole.advance_to(49);
    same_state(whole, split);
    check(std::ranges::equal(whole.gpu().vram(), split.gpu().vram()), "GPU DMA depends on step size");
    check(whole.cpu_state().gpr[2] == 0x00ffffff && whole.cpu_state().gpr[3] == 0x401,
          "GPU linked-list completion registers incorrect");
    check(word(whole.ram(), 0x120) == 0x001f001f && whole.cpu_state().gpr[4] == 1,
          "GPU readback DMA data or block count incorrect");
}

void instruction_cache_invalidation() {
    Rom rom;
    rom.put(0, {
        lui(10, 0xfffe), lui(11, 0x8000), ori(11, 11, 0x100),
        lui(1, 0x2402), ori(1, 1, 1), sw(1, 0, 0x100),
        lui(1, 0x03e0), ori(1, 1, 8), sw(1, 0, 0x104),
        addiu(1, 0, 0x900), sw(1, 10, 0x130),
        jalr(11), nop, addiu(3, 2, 0),
        lui(1, 0x2402), ori(1, 1, 2), sw(1, 0, 0x100),
        jalr(11), nop, addiu(4, 2, 0),
        addiu(1, 0, 0x904), sw(1, 10, 0x130),
        lui(1, 1), mtc0(1, 12), sw(0, 0, 0x100), mtc0(0, 12),
        jalr(11), nop, addiu(5, 2, 0),
    });
    Machine machine(rom.bytes);
    machine.advance_to(38);
    check(machine.cpu_state().gpr[3] == 1 && machine.cpu_state().gpr[4] == 1
          && machine.cpu_state().gpr[5] == 2, "cache ignored stale instructions or tag invalidation");
    check(word(machine.ram(), 0x100) == 0x24020002, "isolated tag write touched main RAM");
}

void movie_dma() {
    Rom rom;
    rom.put(0, {
        lui(8, 0xbf80), lui(1, 0x6000), sw(1, 8, 0x1824),
        lui(1, 0x2800), ori(1, 1, 1), sw(1, 8, 0x1820),
        lui(1, 0xfe00), sw(1, 0, 0x100),
        lui(1, 0x0765), ori(1, 1, 0x43a9), sw(1, 8, 0x10f0),
        lui(1, 0x0083), sw(1, 8, 0x10f4),
        addiu(1, 0, 0x100), sw(1, 8, 0x1080), lui(1, 1), ori(1, 1, 1), sw(1, 8, 0x1084),
        lui(1, 0x0100), ori(1, 1, 0x0201), sw(1, 8, 0x1088),
        addiu(1, 0, 0x180), sw(1, 8, 0x1090), lui(1, 1), ori(1, 1, 16), sw(1, 8, 0x1094),
        lui(1, 0x0100), ori(1, 1, 0x0200), sw(1, 8, 0x1098),
        // A looping ADPCM tone starts while the movie output DMA is pending.
        ori(1, 0, 0x0010), imm(41, 8, 1, 0x1daa),
        ori(1, 0, 0x0200), imm(41, 8, 1, 0x1da6),
        ori(1, 0, 0x0300), imm(41, 8, 1, 0x1da8),
        ori(1, 0, 0x1111), imm(41, 8, 1, 0x1da8), imm(41, 8, 1, 0x1da8),
        imm(41, 8, 1, 0x1da8), imm(41, 8, 1, 0x1da8), imm(41, 8, 1, 0x1da8),
        imm(41, 8, 1, 0x1da8), imm(41, 8, 1, 0x1da8),
        lui(1, 0x3fff), ori(1, 1, 0x3fff), sw(1, 8, 0x1d80), sw(1, 8, 0x1c00),
        lui(1, 0x0200), ori(1, 1, 0x1000), sw(1, 8, 0x1c04),
        ori(1, 0, 0x000f), imm(41, 8, 1, 0x1c08),
        ori(1, 0, 0xc000), imm(41, 8, 1, 0x1daa),
        ori(1, 0, 1), imm(41, 8, 1, 0x1d88),
    });
    Machine board(rom.bytes);
    unsigned samples = 0;
    rse::Tick first_audible = 0;
    board.set_audio_sink([&](rse::Tick tick, auto sample) {
        ++samples;
        check(tick == samples * 768 && sample[0] == sample[1] &&
                  word(board.ram(), 0x180) == 0x80808080,
              "movie video and stereo PCM were delivered out of order");
        if (sample[0] && !first_audible) first_audible = tick;
    });
    board.advance_to(450);
    check(word(board.ram(), 0x180) == 0 && (board.interrupt_status() & 8),
          "MDEC output DMA ran before decode, or input DMA did not interrupt");
    board.advance_to(600);
    for (unsigned i = 0; i < 16; ++i)
        check(word(board.ram(), 0x180 + 4 * i) == 0x80808080, "MDEC decoded data missing from RAM");
    check(word(board.ram(), 0x1c0) == 0 && !board.faulted(), "MDEC DMA exceeded requested output range");
    board.advance_to(768 * 32);
    check(samples == 32 && first_audible != 0 && first_audible <= 4 * 768,
          "movie output and PCM timestamps drifted under split stepping");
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
    rom.put(0, {lui(1, 0x4040), mtc0(1, 12), 0x4a000000}); // Reserved GTE command.
    Machine machine(rom.bytes);
    machine.advance_to(100);
    check(machine.faulted() && machine.tick() == 2 && machine.cpu_state().pc == 0xbfc00008,
          "unimplemented COP2 operation did not stop at its instruction boundary");
    machine.advance_to(100);
    check(machine.tick() == 2, "faulted machine advanced");
    machine.reset();
    check(!machine.faulted() && machine.tick() == 0, "reset did not clear machine fault");
}

struct PadPulse {
    rse::Tick press{}, release{};
    std::uint16_t buttons{};
};

rse::Tick parse_number(std::string_view value, int base = 10) {
    rse::Tick number{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number, base);
    if (error != std::errc{} || end != value.data() + value.size())
        throw std::invalid_argument("invalid BIOS diagnostic argument");
    return number;
}

int probe_bios(const std::filesystem::path& path, rse::Tick limit,
               const std::filesystem::path& capture, std::span<const PadPulse> inputs) {
    if (!limit) throw std::invalid_argument("invalid BIOS tick budget");
    rse::Tick prior_release = 0;
    for (const auto& pulse : inputs) {
        if (!pulse.buttons || pulse.press < prior_release || pulse.press >= pulse.release || pulse.release >= limit)
            throw std::invalid_argument("invalid or overlapping pad interval");
        prior_release = pulse.release;
    }
    std::ifstream file(path, std::ios::binary);
    std::vector<std::uint8_t> firmware(Machine::rom_size);
    if (!file.read(reinterpret_cast<char*>(firmware.data()), firmware.size()) || file.peek() != EOF)
        throw std::runtime_error("expected a 512 KiB BIOS file");
    Machine machine(firmware);
    std::uint64_t irq_digest = 0xcbf29ce484222325;
    unsigned irq_transitions = 0;
    for (rse::Tick i = 0; i < limit && !machine.faulted(); ++i) {
        if (!inputs.empty() && i == inputs.front().release) {
            machine.set_pad_buttons(0);
            inputs = inputs.subspan(1);
        }
        if (!inputs.empty() && i == inputs.front().press) machine.set_pad_buttons(inputs.front().buttons);
        const auto previous_epc = machine.cpu_state().epc;
        const auto prior_irq = machine.interrupt_status();
        machine.advance_to(i + 1);
        const auto new_irq = machine.interrupt_status();
        if (new_irq != prior_irq) {
            irq_digest = (irq_digest ^ machine.tick()) * 0x100000001b3;
            irq_digest = (irq_digest ^ new_irq) * 0x100000001b3;
            ++irq_transitions;
        }
        const auto& cpu = machine.cpu_state();
        const auto code = (cpu.cause >> 2) & 31;
        if (cpu.epc != previous_epc && code != 0 && code != 8) {
            std::cout << "exception tick=" << machine.tick() << std::hex << " code=" << code
                      << " epc=" << cpu.epc << " badv=" << cpu.bad_vaddr << '\n';
            const auto address = cpu.epc + ((cpu.cause >> 31) ? 4 : 0);
            if (address >= 0xbfc00000 && address < 0xbfc80000)
                std::cout << "instruction=" << word(firmware, address - 0xbfc00000) << '\n';
            else if ((address & 0x1fffffffu) < Machine::ram_size)
                std::cout << "instruction=" << word(machine.ram(), address & 0x1fffffffu) << '\n';
            for (unsigned reg = 0; reg < 32; ++reg)
                std::cout << "r" << reg << '=' << cpu.gpr[reg] << ' ';
            std::cout << '\n';
            return 1;
        }
    }
    const auto& cpu = machine.cpu_state();
    auto frame = machine.gpu().scanout();
    std::uint64_t frame_digest = 0xcbf29ce484222325;
    for (auto byte : frame.rgb) frame_digest = (frame_digest ^ byte) * 0x100000001b3;
    std::cout << "tick=" << machine.tick() << " frames=" << machine.gpu().frames()
              << " scanout=" << frame.width << 'x' << frame.height << " irq-transitions=" << irq_transitions
              << " pc=" << std::hex << cpu.pc << " status=" << cpu.status << " gpustat=" << machine.gpu().status()
              << " irq-digest=" << irq_digest << " rgb-digest=" << frame_digest << '\n';
    if (machine.faulted()) {
        if (cpu.pc >= 0xbfc00000 && cpu.pc < 0xbfc80000)
            std::cout << "unhandled instruction=" << word(firmware, cpu.pc - 0xbfc00000) << '\n';
        return 1;
    }
    if (!capture.empty()) {
        if (frame.rgb.empty()) throw std::runtime_error("BIOS display is disabled or has an empty visible range");
        std::ofstream output(capture, std::ios::binary);
        output << "P6\n" << frame.width << ' ' << frame.height << "\n255\n";
        output.write(reinterpret_cast<const char*>(frame.rgb.data()), static_cast<std::streamsize>(frame.rgb.size()));
        output.close();
        if (!output) throw std::runtime_error("could not write BIOS frame capture");
    }
    return 0;
}
}

int main(int argc, char** argv) {
    try {
        if ((argc == 4 || (argc >= 5 && (argc - 5) % 3 == 0)) && std::string_view(argv[1]) == "--bios") {
            std::vector<PadPulse> inputs;
            for (int index = 5; index + 2 < argc; index += 3) {
                const auto mask = parse_number(argv[index + 2], 16);
                if (mask > 0xffff) throw std::invalid_argument("pad mask exceeds 16 bits");
                inputs.push_back({parse_number(argv[index]), parse_number(argv[index + 1]),
                                  static_cast<std::uint16_t>(mask)});
            }
            return probe_bios(argv[2], parse_number(argv[3]), argc >= 5 ? argv[4] : "", inputs);
        }
        if (argc != 1)
            throw std::invalid_argument("usage: rse-ps1-machine-tests [--bios PATH TICKS [PPM [PRESS RELEASE HEX-MASK]...]]");
        memory_map();
        timer_interrupt();
        ordering_table();
        dma_error_and_retry();
        gpu_dma_order();
        instruction_cache_invalidation();
        movie_dma();
        unaligned_store_and_timer_flags();
        unsupported_operation_is_bounded();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
