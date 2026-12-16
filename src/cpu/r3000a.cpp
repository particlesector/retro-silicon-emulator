// SPDX-License-Identifier: Apache-2.0
#include <rse/cpu/r3000a.hpp>

#include <limits>

namespace rse::cpu {
namespace {
constexpr std::uint32_t reset_vector = 0xbfc00000;
constexpr std::uint32_t bootstrap_vectors = 1u << 22;
constexpr std::uint32_t irq_input = 1u << 10;
constexpr std::uint32_t software_irq_mask = 3u << 8;
constexpr std::uint32_t status_writable = 0xf04fff3fu;
constexpr std::uint32_t cache_isolation = 1u << 16;
constexpr unsigned interrupt = 0;
constexpr unsigned address_error_load = 4;
constexpr unsigned address_error_store = 5;
constexpr unsigned syscall = 8;
constexpr unsigned breakpoint = 9;
constexpr unsigned reserved_instruction = 10;
constexpr unsigned coprocessor_unusable = 11;
constexpr unsigned overflow = 12;
}

R3000a::R3000a(R3000aBus& bus) : bus_(bus) {
    reset();
}

void R3000a::reset() {
    state_ = {};
    state_.pc = reset_vector;
    state_.status = bootstrap_vectors;
    next_pc_ = reset_vector + 4;
    delay_slot_ = false;
    branch_taken_ = false;
    pending_load_ = {};
    cop0_debug_ = {};
}

void R3000a::set_irq(bool asserted) {
    state_.cause = (state_.cause & ~irq_input) | (asserted ? irq_input : 0u);
}

void R3000a::write(RegisterWrite result) {
    if (result.target != 0)
        state_.gpr[result.target] = result.value;
}

void R3000a::exception(unsigned code, unsigned coprocessor) {
    write(pending_load_);
    pending_load_ = {};
    state_.epc = delay_slot_ ? state_.pc - 4 : state_.pc;
    constexpr std::uint32_t branch_delay = 1u << 31;
    constexpr std::uint32_t branch_taken = 1u << 30;
    constexpr std::uint32_t exception_code_mask = 0x7c;
    constexpr std::uint32_t coprocessor_mask = 3u << 28;
    state_.cause = (state_.cause & ~(branch_delay | branch_taken | exception_code_mask | coprocessor_mask))
        | (code << 2) | (coprocessor << 28) | (delay_slot_ ? branch_delay : 0u);
    if (delay_slot_ && branch_taken_) {
        state_.cause |= branch_taken;
        state_.branch_target = next_pc_;
    }
    state_.status = (state_.status & ~0x3fu) | ((state_.status << 2) & 0x3fu);
    state_.pc = (state_.status & bootstrap_vectors) ? 0xbfc00180u : 0x80000080u;
    next_pc_ = state_.pc + 4;
    delay_slot_ = false;
    branch_taken_ = false;
}

void R3000a::address_error(std::uint32_t address, bool store) {
    state_.bad_vaddr = address;
    exception(store ? address_error_store : address_error_load);
}

std::uint32_t R3000a::read_cop0(unsigned index) const {
    switch (index) {
    case 3: case 5: case 7: case 9: case 11:
        return cop0_debug_[index];
    case 6: return state_.branch_target;
    case 8: return state_.bad_vaddr;
    case 12: return state_.status;
    case 13: return state_.cause;
    case 14: return state_.epc;
    case 15: return 2; // R3000A processor revision
    default: return 0;
    }
}

void R3000a::write_cop0(unsigned index, std::uint32_t value) {
    switch (index) {
    case 3: case 5: case 9: case 11:
        cop0_debug_[index] = value;
        break;
    case 7: cop0_debug_[index] = value & 0xff80f03fu; break;
    case 12: state_.status = value & status_writable; break;
    case 13: state_.cause = (state_.cause & ~software_irq_mask) | (value & software_irq_mask); break;
    default: break;
    }
}

bool R3000a::step() {
    if ((state_.status & 1u) && (state_.cause & state_.status & 0xff00u)) {
        exception(interrupt);
        return true;
    }
    const bool user_mode = (state_.status & 2u) != 0;
    if ((state_.pc & 3u) || (user_mode && (state_.pc >> 31))) {
        address_error(state_.pc);
        return true;
    }

    std::uint32_t instruction;
    try {
        instruction = bus_.fetch_word(state_.pc);
    } catch (const R3000aBusError&) {
        exception(6);
        return true;
    }
    try {
        return execute(instruction);
    } catch (const R3000aBusError&) {
        exception(7);
        return true;
    }
}

bool R3000a::execute(std::uint32_t instruction) {
    const bool user_mode = (state_.status & 2u) != 0;
    const auto opcode = instruction >> 26;
    const auto rs = (instruction >> 21) & 31u;
    const auto rt = (instruction >> 16) & 31u;
    const auto rd = (instruction >> 11) & 31u;
    const auto shift_amount = (instruction >> 6) & 31u;
    const auto function = instruction & 63u;
    const auto immediate = static_cast<std::uint32_t>(static_cast<std::int16_t>(instruction));
    const auto source = state_.gpr[rs];
    const auto target = state_.gpr[rt];
    const auto signed_source = static_cast<std::int32_t>(source);
    const auto signed_target = static_cast<std::int32_t>(target);
    auto following_pc = next_pc_ + 4;
    bool branch = false;
    bool branch_taken = false;
    RegisterWrite result{};
    RegisterWrite load{};
    const auto address = source + immediate;
    const auto set_branch = [&](bool taken) {
        branch = true;
        branch_taken = taken;
        if (taken) following_pc = state_.pc + 4 + (immediate << 2);
    };
    const auto range_error = [](std::int64_t value) {
        return value < std::numeric_limits<std::int32_t>::min()
            || value > std::numeric_limits<std::int32_t>::max();
    };
    const auto trap = [this](unsigned code, unsigned coprocessor = 0) {
        exception(code, coprocessor);
        return true;
    };

    switch (opcode) {
    case 0x00:
        switch (function) {
        case 0x00: result = {rd, target << shift_amount}; break;
        case 0x02: result = {rd, target >> shift_amount}; break;
        case 0x03: result = {rd, static_cast<std::uint32_t>(signed_target >> shift_amount)}; break;
        case 0x04: result = {rd, target << (source & 31u)}; break;
        case 0x06: result = {rd, target >> (source & 31u)}; break;
        case 0x07: result = {rd, static_cast<std::uint32_t>(signed_target >> (source & 31u))}; break;
        case 0x08: case 0x09: // JR, JALR
            if (delay_slot_) return false;
            branch = true;
            branch_taken = true;
            following_pc = source;
            if (function == 0x09) result = {rd, state_.pc + 8};
            break;
        case 0x0c: return trap(syscall);
        case 0x0d: return trap(breakpoint);
        case 0x10: result = {rd, state_.hi}; break;
        case 0x11: state_.hi = source; break;
        case 0x12: result = {rd, state_.lo}; break;
        case 0x13: state_.lo = source; break;
        case 0x18: case 0x19: { // MULT, MULTU
            const auto product = function == 0x18
                ? static_cast<std::uint64_t>(std::int64_t{signed_source} * signed_target)
                : std::uint64_t{source} * target;
            state_.hi = static_cast<std::uint32_t>(product >> 32);
            state_.lo = static_cast<std::uint32_t>(product);
            break;
        }
        case 0x1a: // DIV
            if (signed_target == 0) {
                state_.hi = source;
                state_.lo = signed_source < 0 ? 1u : 0xffffffffu;
            } else {
                state_.hi = static_cast<std::uint32_t>(std::int64_t{signed_source} % signed_target);
                state_.lo = static_cast<std::uint32_t>(std::int64_t{signed_source} / signed_target);
            }
            break;
        case 0x1b: // DIVU
            state_.hi = target == 0 ? source : source % target;
            state_.lo = target == 0 ? 0xffffffffu : source / target;
            break;
        case 0x20: case 0x22: { // ADD, SUB
            const auto value = function == 0x20
                ? std::int64_t{signed_source} + signed_target
                : std::int64_t{signed_source} - signed_target;
            if (range_error(value)) return trap(overflow);
            result = {rd, static_cast<std::uint32_t>(value)};
            break;
        }
        case 0x21: result = {rd, source + target}; break;
        case 0x23: result = {rd, source - target}; break;
        case 0x24: result = {rd, source & target}; break;
        case 0x25: result = {rd, source | target}; break;
        case 0x26: result = {rd, source ^ target}; break;
        case 0x27: result = {rd, ~(source | target)}; break;
        case 0x2a: result = {rd, signed_source < signed_target}; break;
        case 0x2b: result = {rd, source < target}; break;
        default: return trap(reserved_instruction);
        }
        break;
    case 0x01: // REGIMM
        if (rt != 0 && rt != 1 && rt != 16 && rt != 17)
            return trap(reserved_instruction);
        if (delay_slot_) return false;
        set_branch((signed_source >= 0) == ((rt & 1u) != 0));
        if (rt & 16u) result = {31, state_.pc + 8};
        break;
    case 0x02: case 0x03: // J, JAL
        if (delay_slot_) return false;
        branch = true;
        branch_taken = true;
        following_pc = ((state_.pc + 4) & 0xf0000000u) | ((instruction & 0x03ffffffu) << 2);
        if (opcode == 0x03) result = {31, state_.pc + 8};
        break;
    case 0x04: // BEQ
    case 0x05: // BNE
        if (delay_slot_) return false;
        set_branch((source == target) == (opcode == 0x04));
        break;
    case 0x06: case 0x07: // BLEZ, BGTZ
        if (delay_slot_) return false;
        set_branch((signed_source <= 0) == (opcode == 0x06));
        break;
    case 0x08: { // ADDI
        const auto value = std::int64_t{signed_source} + static_cast<std::int32_t>(immediate);
        if (range_error(value)) return trap(overflow);
        result = {rt, static_cast<std::uint32_t>(value)};
        break;
    }
    case 0x09: // ADDIU
        result = {rt, source + immediate};
        break;
    case 0x0a: result = {rt, signed_source < static_cast<std::int32_t>(immediate)}; break;
    case 0x0b: result = {rt, source < immediate}; break;
    case 0x0c: result = {rt, source & (instruction & 0xffffu)}; break;
    case 0x0d: result = {rt, source | (instruction & 0xffffu)}; break;
    case 0x0e: result = {rt, source ^ (instruction & 0xffffu)}; break;
    case 0x0f: // LUI
        result = {rt, instruction << 16};
        break;
    case 0x10: // COP0
        if (user_mode && !(state_.status & (1u << 28))) return trap(coprocessor_unusable);
        if (rs == 0) {
            if (rd < 3 || rd == 4 || rd == 10) return trap(reserved_instruction);
            load = {rt, read_cop0(rd)};
        } else if (rs == 4) {
            write_cop0(rd, target);
        } else if (rs == 8 && rt <= 1) {
            if (!(state_.status & (1u << 28))) return trap(coprocessor_unusable);
            if (delay_slot_) return false;
            set_branch(rt == 0);
        } else if (instruction == 0x42000010u) {
            state_.status = (state_.status & ~0x0fu) | ((state_.status >> 2) & 0x0fu);
        } else {
            return trap(reserved_instruction);
        }
        break;
    case 0x30: case 0x38: // LWC0, SWC0
        return trap(coprocessor_unusable);
    case 0x11: case 0x12: case 0x13:
    case 0x31: case 0x32: case 0x33:
    case 0x39: case 0x3a: case 0x3b: {
        const auto coprocessor = opcode & 3u;
        if (!(state_.status & (1u << (28 + coprocessor))))
            return trap(coprocessor_unusable, coprocessor);
        return false;
    }
    case 0x20: case 0x21: case 0x23: case 0x24: case 0x25: { // LB, LH, LW, LBU, LHU
        const unsigned width = opcode == 0x23 ? 4 : ((opcode & 1u) ? 2 : 1);
        if ((address & (width - 1)) || (user_mode && (address >> 31))) {
            address_error(address);
            return true;
        }
        if (state_.status & cache_isolation) return false;
        const auto byte = address & 3u;
        auto value = bus_.read_word(address & ~3u, ((1u << width) - 1) << byte) >> (byte * 8);
        if (width == 1) {
            value &= 0xffu;
            if (opcode == 0x20) value = static_cast<std::uint32_t>(static_cast<std::int8_t>(value));
        } else if (width == 2) {
            value &= 0xffffu;
            if (opcode == 0x21) value = static_cast<std::uint32_t>(static_cast<std::int16_t>(value));
        }
        load = {rt, value};
        break;
    }
    case 0x22: // LWL
    case 0x26: { // LWR
        if (user_mode && (address >> 31)) {
            address_error(address);
            return true;
        }
        if (state_.status & cache_isolation) return false;
        // The merge reads a pending load to the same register directly.
        const auto merge = pending_load_.target == rt ? pending_load_.value : target;
        const auto shift = (address & 3u) * 8;
        if (opcode == 0x22) {
            const auto left_shift = 24 - shift;
            const auto word = bus_.read_word(address & ~3u, 15u >> (left_shift / 8));
            load = {rt, (merge & ~(0xffffffffu << left_shift)) | (word << left_shift)};
        } else {
            const auto word = bus_.read_word(address & ~3u, (15u << (shift / 8)) & 15u);
            load = {rt, (merge & ~(0xffffffffu >> shift)) | (word >> shift)};
        }
        break;
    }
    case 0x28: case 0x29: case 0x2b: { // SB, SH, SW
        const unsigned width = opcode == 0x2b ? 4 : ((opcode & 1u) ? 2 : 1);
        if ((address & (width - 1)) || (user_mode && (address >> 31))) {
            address_error(address, true);
            return true;
        }
        const auto byte = address & 3u;
        if (state_.status & cache_isolation) return false;
        bus_.write_word(address & ~3u, target << (byte * 8), ((1u << width) - 1) << byte);
        break;
    }
    case 0x2a: case 0x2e: { // SWL, SWR
        if (user_mode && (address >> 31)) {
            address_error(address, true);
            return true;
        }
        if (state_.status & cache_isolation) return false;
        const auto byte = address & 3u;
        if (opcode == 0x2a)
            bus_.write_word(address & ~3u, target >> ((3 - byte) * 8), 15u >> (3 - byte));
        else
            bus_.write_word(address & ~3u, target << (byte * 8), (15u << byte) & 15u);
        break;
    }
    default:
        return trap(reserved_instruction);
    }

    if (pending_load_.target != load.target)
        write(pending_load_);
    write(result);
    pending_load_ = load.target == 0 ? RegisterWrite{} : load;
    state_.pc = next_pc_;
    next_pc_ = following_pc;
    delay_slot_ = branch;
    branch_taken_ = branch_taken;
    return true;
}

} // namespace rse::cpu
