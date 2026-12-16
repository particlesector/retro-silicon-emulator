// SPDX-License-Identifier: Apache-2.0
#include <rse/cpu/r3000a.hpp>

#include <initializer_list>
#include <iostream>
#include <map>
#include <stdexcept>

namespace {
using namespace rse::cpu;
constexpr std::uint32_t reset_vector = 0xbfc00000;

struct TestBus : R3000aBus {
    explicit TestBus(std::initializer_list<std::uint32_t> program) {
        auto address = reset_vector;
        for (const auto instruction : program) {
            code.emplace(address, instruction);
            address += 4;
        }
    }

    std::uint32_t fetch_word(std::uint32_t address) override { return code.at(address); }
    std::uint32_t read_word(std::uint32_t address, unsigned) override { return data.at(address); }
    void write_word(std::uint32_t, std::uint32_t, unsigned) override {
        throw std::runtime_error("unexpected store");
    }

    std::map<std::uint32_t, std::uint32_t> code;
    std::map<std::uint32_t, std::uint32_t> data;
};

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void run(R3000a& cpu, unsigned instructions) {
    for (unsigned i = 0; i < instructions; ++i)
        check(cpu.step(), "unexpected unimplemented instruction");
}

void load_delay() {
    TestBus bus{
        0x24010007, // addiu r1, r0, 7
        0x8c010040, // lw r1, 64(r0)
        0x24220000, // addiu r2, r1, 0
        0x24230000, // addiu r3, r1, 0
        0x8c000040, // lw r0, 64(r0)
        0x00000000, // nop
    };
    bus.data.emplace(64, 42);
    R3000a cpu(bus);
    check(cpu.state().pc == reset_vector, "incorrect reset vector");
    run(cpu, 6);
    check(cpu.state().gpr[2] == 7, "load visible in delay slot");
    check(cpu.state().gpr[3] == 42, "load absent after delay slot");
    check(cpu.state().gpr[0] == 0, "load overwrote r0");
    cpu.reset();
    check(cpu.state().pc == reset_vector, "reset did not restore vector");
    run(cpu, 2);
    cpu.reset();
    run(cpu, 1);
    check(cpu.state().gpr[1] == 7, "reset retained a pending load");
}

void branch_delay() {
    TestBus bus{
        0x10000002, // beq r0, r0, target
        0x24010001, // addiu r1, r0, 1
        0x24020002, // addiu r2, r0, 2 (skipped)
        0x24030003, // target: addiu r3, r0, 3
    };
    R3000a cpu(bus);
    run(cpu, 3);
    check(cpu.state().gpr[1] == 1, "branch slot did not execute");
    check(cpu.state().gpr[2] == 0, "taken branch executed fallthrough");
    check(cpu.state().gpr[3] == 3, "branch target did not execute");
}

void address_error_in_delay_slot() {
    for (const auto branch : {0x10000002u, 0x14000002u}) {
        TestBus bus{
            0x24010007, // addiu r1, r0, 7
            branch,     // beq taken or bne untaken
            0x8c010001, // lw r1, 1(r0)
        };
        R3000a cpu(bus);
        run(cpu, 3);
        const auto& state = cpu.state();
        check(state.bad_vaddr == 1, "incorrect fault address");
        const bool taken = branch == 0x10000002u;
        check(state.cause == (taken ? 0xc0000010u : 0x80000010u),
              "incorrect cause or branch-delay flags");
        check(state.branch_target == (taken ? reset_vector + 16 : 0),
              "incorrect saved branch target");
        check(state.epc == reset_vector + 4, "EPC did not point to the branch");
        check(state.gpr[1] == 7, "faulting load changed destination");
        check(state.pc == 0xbfc00180, "incorrect bootstrap exception vector");
    }
}

void unaligned_load_pair() {
    TestBus bus{
        0x88010044, // lwl r1, 68(r0)
        0x98010041, // lwr r1, 65(r0)
        0x24220000, // addiu r2, r1, 0
        0x24230000, // addiu r3, r1, 0
    };
    bus.data.emplace(64, 0x33221100);
    bus.data.emplace(68, 0x77665544);
    R3000a cpu(bus);
    run(cpu, 4);
    check(cpu.state().gpr[2] == 0, "unaligned pair bypassed the final load delay");
    check(cpu.state().gpr[3] == 0x44332211, "unaligned word merge was incorrect");
}

void integer_alu() {
    struct Case {
        unsigned function;
        std::uint32_t expected;
    };
    constexpr Case cases[]{
        {0x04, 0x50}, {0x06, 0x20000005}, {0x07, 0xe0000005},
        {0x21, 0x80000016}, {0x23, 0x7fffffee}, {0x24, 0},
        {0x25, 0x80000016}, {0x26, 0x80000016}, {0x27, 0x7fffffe9},
        {0x2a, 0}, {0x2b, 1},
    };
    for (const auto& test : cases) {
        TestBus bus{
            0x24010002, // addiu r1, r0, 2
            0x3c028000, // lui r2, 0x8000
            0x34420014, // ori r2, r2, 0x14
            0x00221800u | test.function,
        };
        R3000a cpu(bus);
        run(cpu, 4);
        check(cpu.state().gpr[3] == test.expected, "integer ALU result incorrect");
    }
}

void multiply_divide() {
    struct Case {
        unsigned function;
        std::uint32_t rhs;
        std::uint32_t hi;
        std::uint32_t lo;
    };
    constexpr Case cases[]{
        {0x18, 0xffffffff, 0, 0x80000000},
        {0x19, 0xffffffff, 0x7fffffff, 0x80000000},
        {0x1a, 0xffffffff, 0, 0x80000000},
        {0x1a, 0, 0x80000000, 1},
        {0x1b, 0, 0x80000000, 0xffffffff},
        {0x1b, 3, 2, 0x2aaaaaaa},
    };
    for (const auto& test : cases) {
        TestBus bus{
            0x3c018000, // lui r1, 0x8000
            0x3c020000u | (test.rhs >> 16),
            0x34420000u | (test.rhs & 0xffffu),
            0x00220000u | test.function,
            0x00001810, // mfhi r3
            0x00002012, // mflo r4
        };
        R3000a cpu(bus);
        run(cpu, 6);
        check(cpu.state().gpr[3] == test.hi && cpu.state().gpr[4] == test.lo,
              "multiply/divide result incorrect");
    }
}

void link_and_return() {
    TestBus bus{
        0x0ff00004, // jal 0xbfc00010
        0x27e10000, // addiu r1, r31, 0 (delay slot)
        0x24040004, // return: addiu r4, r0, 4
        0x00000000, // nop
        0x03e00008, // jr r31
        0x24020002, // addiu r2, r0, 2 (delay slot)
    };
    R3000a cpu(bus);
    run(cpu, 5);
    check(cpu.state().gpr[1] == reset_vector + 8 && cpu.state().gpr[2] == 2
          && cpu.state().gpr[4] == 4, "call, delay slot or return incorrect");
}

void precise_exceptions() {
    struct Case {
        std::uint32_t instruction;
        unsigned code;
    };
    constexpr Case cases[]{
        {0x20230001, 12}, // addi r3, r1, 1
        {0xac010001, 5},  // sw r1, 1(r0)
        {0x0000000c, 8},  // syscall
        {0x0000000d, 9},  // break
        {0xffffffff, 10}, // reserved
    };
    for (const auto& test : cases) {
        TestBus bus{
            0x3c017fff, // lui r1, 0x7fff
            0x3421ffff, // ori r1, r1, 0xffff
            0x8c020040, // lw r2, 64(r0)
            test.instruction,
        };
        bus.data.emplace(64, 42);
        R3000a cpu(bus);
        run(cpu, 4);
        check(cpu.state().cause == test.code << 2 && cpu.state().epc == reset_vector + 12,
              "exception Cause or EPC incorrect");
        check(cpu.state().gpr[2] == 42 && cpu.state().gpr[3] == 0,
              "exception did not preserve precise register state");
    }
}

void interrupt_with_pending_load() {
    TestBus bus{
        0x3c010040, // lui r1, 0x0040
        0x34210401, // ori r1, r1, 0x0401
        0x40816000, // mtc0 r1, Status
        0x8c020040, // lw r2, 64(r0)
        0x24030003, // addiu r3, r0, 3 (interrupted)
    };
    bus.data.emplace(64, 42);
    R3000a cpu(bus);
    run(cpu, 4);
    check(cpu.state().gpr[2] == 0, "load completed before interrupt arbitration");
    cpu.set_irq(true);
    run(cpu, 1);
    check(cpu.state().gpr[2] == 42 && cpu.state().gpr[3] == 0, "IRQ broke load retirement");
    check(cpu.state().cause == 0x400 && cpu.state().epc == reset_vector + 16
          && cpu.state().status == 0x00400404, "interrupt COP0 state incorrect");
}

void geometry_coprocessor() {
    TestBus bus{
        0x3c014040, // lui r1, 0x4040
        0x40816000, // mtc0 r1, Status
        0x24020003, // addiu r2, r0, 3
        0x48824800, // mtc2 r2, IR1
        0x4a000028, // sqr
        0x48034800, // mfc2 r3, IR1
        0x24640000, // addiu r4, r3, 0
        0x24650000, // addiu r5, r3, 0
    };
    R3000a cpu(bus);
    run(cpu, 8);
    check(cpu.state().gpr[4] == 0 && cpu.state().gpr[5] == 9,
          "COP2 arithmetic or delayed data-register read incorrect");
}
} // namespace

int main() {
    try {
        load_delay();
        branch_delay();
        address_error_in_delay_slot();
        unaligned_load_pair();
        integer_alu();
        multiply_divide();
        link_and_return();
        precise_exceptions();
        interrupt_with_pending_load();
        geometry_coprocessor();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
