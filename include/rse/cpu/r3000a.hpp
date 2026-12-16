// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <rse/chips/ps1_gte.hpp>

#include <array>
#include <cstdint>

namespace rse::cpu {

// A bus may throw this for an address for which it cannot complete a transaction.
struct R3000aBusError {};

// The bus outlives the CPU. Addresses here are CPU addresses before board mapping.
class R3000aBus {
public:
    virtual ~R3000aBus() = default;
    virtual std::uint32_t fetch_word(std::uint32_t address) = 0;
    // The address is word-aligned. Bit 0 of lanes selects the lowest byte.
    virtual std::uint32_t read_word(std::uint32_t address, unsigned lanes = 15) = 0;
    virtual void write_word(std::uint32_t address, std::uint32_t value, unsigned lanes) = 0;
};

struct R3000aState {
    std::array<std::uint32_t, 32> gpr{};
    std::uint32_t pc{};
    std::uint32_t status{};
    std::uint32_t cause{};
    std::uint32_t epc{};
    std::uint32_t branch_target{};
    std::uint32_t bad_vaddr{};
    std::uint32_t hi{};
    std::uint32_t lo{};
    bool operator==(const R3000aState&) const = default;
};

// Instruction-level interpreter. Step does not represent an elapsed clock count.
class R3000a {
public:
    explicit R3000a(R3000aBus& bus);
    void reset();
    // The PS1 interrupt controller drives hardware interrupt input IP2.
    void set_irq(bool asserted);
    void set_cache_control(std::uint32_t value) { cache_control_ = value & ~0x440u; }
    [[nodiscard]] std::uint32_t cache_control() const { return cache_control_; }
    // Returns false for an unimplemented instruction without advancing the CPU.
    bool step();
    [[nodiscard]] const R3000aState& state() const { return state_; }
    [[nodiscard]] const chips::Ps1Gte& gte() const { return gte_; }

private:
    struct RegisterWrite {
        unsigned target{};
        std::uint32_t value{};
    };

    void exception(unsigned code, unsigned coprocessor = 0);
    bool execute(std::uint32_t instruction);
    void address_error(std::uint32_t address, bool store = false);
    void write(RegisterWrite result);
    std::uint32_t read_cop0(unsigned index) const;
    void write_cop0(unsigned index, std::uint32_t value);
    std::uint32_t fetch_instruction(std::uint32_t address);
    std::uint32_t read_data(std::uint32_t address, unsigned lanes = 15);
    void write_data(std::uint32_t address, std::uint32_t value, unsigned lanes, std::uint32_t isolated_value);

    R3000aBus& bus_;
    R3000aState state_{};
    std::uint32_t next_pc_{};
    bool delay_slot_{};
    bool branch_taken_{};
    RegisterWrite pending_load_{};
    std::array<std::uint32_t, 16> cop0_debug_{};
    chips::Ps1Gte gte_;
    struct CacheLine {
        std::array<std::uint32_t, 4> words{};
        std::uint32_t tag{};
        unsigned valid{};
    };
    std::array<CacheLine, 256> instruction_cache_{};
    std::uint32_t cache_control_{};
};

} // namespace rse::cpu
