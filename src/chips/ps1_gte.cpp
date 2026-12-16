// SPDX-License-Identifier: Apache-2.0
#include <rse/chips/ps1_gte.hpp>

#include <algorithm>
#include <bit>
#include <limits>

namespace rse::chips {
namespace {
constexpr std::int32_t signed16(std::uint32_t value) { return static_cast<std::int16_t>(value); }
constexpr std::uint32_t unsigned32(std::int64_t value) { return static_cast<std::uint32_t>(value); }
constexpr std::int32_t signed32(std::uint32_t value) { return static_cast<std::int32_t>(value); }
constexpr unsigned rgb_component(std::uint32_t value, unsigned i) { return (value >> (i * 8)) & 255; }
constexpr unsigned error_summary_mask = 0x7f87e000;
constexpr std::int64_t fixed_one = 4096;

bool signed_data(unsigned index) {
    return index == 1 || index == 3 || index == 5 || (index >= 8 && index <= 11);
}
}

void Ps1Gte::reset() {
    data_ = {};
    control_ = {};
    shift_ = 0;
    positive_limit_ = false;
}

std::uint32_t Ps1Gte::read_data(unsigned index) const {
    index &= 31;
    if (index == 15) return data_[14];
    if (index == 28 || index == 29) {
        unsigned rgb = 0;
        for (unsigned i = 0; i < 3; ++i)
            rgb |= static_cast<unsigned>(std::clamp(signed16(data_[9 + i]) / 128, 0, 31)) << (5 * i);
        return rgb;
    }
    return data_[index];
}

std::uint32_t Ps1Gte::read_control(unsigned index) const {
    return control_[index & 31];
}

void Ps1Gte::write_data(unsigned index, std::uint32_t value) {
    index &= 31;
    if (index == 15) {
        push_xy(value);
    } else if (index == 28) {
        for (unsigned i = 0; i < 3; ++i) data_[9 + i] = ((value >> (i * 5)) & 31) * 128;
    } else if (index == 30) {
        data_[30] = value;
        data_[31] = static_cast<unsigned>((value >> 31) ? std::countl_one(value) : std::countl_zero(value));
    } else if (index != 29 && index != 31) {
        if (signed_data(index)) value = unsigned32(signed16(value));
        else if (index == 7 || (index >= 16 && index <= 19)) value &= 0xffff;
        data_[index] = value;
    }
}

void Ps1Gte::write_control(unsigned index, std::uint32_t value) {
    index &= 31;
    switch (index) {
    case 4: case 12: case 20: case 26: case 27: case 29: case 30:
        value = unsigned32(signed16(value));
        break;
    case 31:
        value &= 0x7ffff000;
        if (value & error_summary_mask) value |= 1u << 31;
        break;
    default: break;
    }
    control_[index] = value;
}

Ps1Gte::Vector Ps1Gte::ir() const {
    return {signed16(data_[9]), signed16(data_[10]), signed16(data_[11])};
}

Ps1Gte::Vector Ps1Gte::vector(unsigned index) const {
    if (index == 3) return ir();
    return {signed16(data_[index * 2]), signed16(data_[index * 2] >> 16), signed16(data_[index * 2 + 1])};
}

std::int32_t Ps1Gte::coefficient(unsigned matrix, unsigned row, unsigned column) const {
    if (matrix == 3) {
        if (row == 1) return signed16(control_[1]);
        if (row == 2) return signed16(control_[2]);
        const auto red = static_cast<int>(rgb_component(data_[6], 0)) * 16;
        return column == 0 ? -red : (column == 1 ? red : signed16(data_[8]));
    }
    const unsigned element = row * 3 + column;
    return signed16(control_[matrix * 8 + element / 2] >> ((element & 1) * 16));
}

std::int64_t Ps1Gte::truncate_accumulator(unsigned axis, std::int64_t value) {
    constexpr std::int64_t sign = std::int64_t{1} << 43;
    if (value >= sign) control_[31] |= 1u << (30 - axis);
    if (value < -sign) control_[31] |= 1u << (27 - axis);
    return ((value & (sign * 2 - 1)) ^ sign) - sign;
}

std::int32_t Ps1Gte::saturate(std::int64_t value, int low, int high, unsigned flag) {
    const auto result = std::clamp(value, std::int64_t{low}, std::int64_t{high});
    if (result != value) control_[31] |= 1u << flag;
    return static_cast<std::int32_t>(result);
}

Ps1Gte::Accumulator Ps1Gte::transform(unsigned matrix, const Vector& input, unsigned translation) {
    Accumulator result{};
    for (unsigned axis = 0; axis < 3; ++axis) {
        std::int64_t sum = translation == 3 ? 0 : std::int64_t{signed32(control_[5 + translation * 8 + axis])} * fixed_one;
        sum = truncate_accumulator(axis, sum + std::int64_t{coefficient(matrix, axis, 0)} * input[0]);
        if (translation == 2) {
            // The far-color selector discards the first product and translation.
            saturate(signed32(unsigned32(sum >> shift_)), -32768, 32767, 24 - axis);
            sum = 0;
        }
        for (unsigned col = 1; col < 3; ++col)
            sum = truncate_accumulator(axis, sum + std::int64_t{coefficient(matrix, axis, col)} * input[col]);
        result[axis] = sum;
    }
    return result;
}

void Ps1Gte::write_vector(const Accumulator& values) {
    for (unsigned axis = 0; axis < 3; ++axis) {
        const auto value = truncate_accumulator(axis, values[axis]) >> shift_;
        data_[25 + axis] = unsigned32(value);
        data_[9 + axis] = unsigned32(saturate(signed32(data_[25 + axis]), positive_limit_ ? 0 : -32768, 32767, 24 - axis));
    }
}

void Ps1Gte::write_mac0(std::int64_t value) {
    if (value > std::numeric_limits<std::int32_t>::max()) control_[31] |= 1u << 16;
    if (value < std::numeric_limits<std::int32_t>::min()) control_[31] |= 1u << 15;
    data_[24] = unsigned32(value);
}

void Ps1Gte::push_xy(std::uint32_t xy) {
    data_[12] = data_[13];
    data_[13] = data_[14];
    data_[14] = xy;
}

unsigned Ps1Gte::perspective_ratio(unsigned depth) {
    const unsigned h = control_[26] & 0xffff;
    if (h >= depth * 2) {
        control_[31] |= 1u << 17;
        return 0x1ffff;
    }
    const auto shift = std::countl_zero(static_cast<std::uint16_t>(depth));
    unsigned divisor = depth << shift;
    const unsigned index = (divisor - 0x7fc0) >> 7;
    const unsigned reciprocal = std::max(0x101u, (0x40000u / (index + 0x100) + 1) / 2);
    divisor = (0x2000080u - divisor * reciprocal) >> 8;
    divisor = (0x80u + divisor * reciprocal) >> 8;
    return static_cast<unsigned>(std::min<std::uint64_t>(0x1ffff,
        ((std::uint64_t{h} << shift) * divisor + 0x8000) >> 16));
}

void Ps1Gte::project(unsigned index, bool last) {
    const auto values = transform(0, vector(index), 0);
    const auto old_ir3_flag = control_[31] & (1u << 22);
    write_vector(values);
    const auto z = values[2] >> 12;
    control_[31] = (control_[31] & ~(1u << 22)) | old_ir3_flag;
    saturate(z, -32768, 32767, 22);
    for (unsigned i = 16; i < 19; ++i) data_[i] = data_[i + 1];
    data_[19] = unsigned32(saturate(z, 0, 65535, 18));
    const auto ratio = std::int64_t{perspective_ratio(data_[19])};
    const auto xy = ir();
    const auto x = ratio * xy[0] + signed32(control_[24]);
    const auto y = ratio * xy[1] + signed32(control_[25]);
    write_mac0(x);
    write_mac0(y);
    const auto sx = unsigned32(saturate(x >> 16, -1024, 1023, 14)) & 0xffff;
    const auto sy = unsigned32(saturate(y >> 16, -1024, 1023, 13)) & 0xffff;
    push_xy(sx | (sy << 16));
    if (last) {
        const auto depth = ratio * signed16(control_[27]) + signed32(control_[28]);
        write_mac0(depth);
        data_[8] = unsigned32(saturate(depth >> 12, 0, 4096, 12));
    }
}

void Ps1Gte::push_color() {
    data_[20] = data_[21];
    data_[21] = data_[22];
    auto color = data_[6] & 0xff000000;
    for (unsigned i = 0; i < 3; ++i)
        color |= unsigned32(saturate(signed32(data_[25 + i]) >> 4, 0, 255, 21 - i)) << (8 * i);
    data_[22] = color;
}

Ps1Gte::Accumulator Ps1Gte::modulate(std::uint32_t rgb) const {
    const auto input = ir();
    Accumulator result;
    for (unsigned i = 0; i < 3; ++i) result[i] = std::int64_t{rgb_component(rgb, i)} * input[i] * 16;
    return result;
}

void Ps1Gte::depth_cue(const Accumulator& base) {
    Accumulator result;
    for (unsigned i = 0; i < 3; ++i) {
        const auto difference = truncate_accumulator(i, std::int64_t{signed32(control_[21 + i])} * fixed_one - base[i]);
        const auto limited = saturate(signed32(unsigned32(difference >> shift_)), -32768, 32767, 24 - i);
        result[i] = base[i] + std::int64_t{limited} * signed16(data_[8]);
    }
    write_vector(result);
}

bool Ps1Gte::execute(std::uint32_t command) {
    const unsigned function = command & 63;
    const auto old_flags = control_[31];
    control_[31] = 0;
    shift_ = (command & (1u << 19)) ? 12 : 0;
    positive_limit_ = (command & (1u << 10)) != 0;
    switch (function) {
    case 0x01: project(0, true); break;
    case 0x30:
        for (unsigned i = 0; i < 3; ++i) project(i, i == 2);
        break;
    case 0x06: {
        const auto area = [&](unsigned a, unsigned b) {
            return std::int64_t{signed16(data_[12 + a])} * signed16(data_[12 + b] >> 16)
                - std::int64_t{signed16(data_[12 + b])} * signed16(data_[12 + a] >> 16);
        };
        write_mac0(area(0, 1) + area(1, 2) + area(2, 0));
        break;
    }
    case 0x0c: {
        const auto input = ir();
        const auto d1 = coefficient(0, 0, 0), d2 = coefficient(0, 1, 1), d3 = coefficient(0, 2, 2);
        write_vector({input[2] * d2 - input[1] * d3, input[0] * d3 - input[2] * d1,
                      input[1] * d1 - input[0] * d2});
        break;
    }
    case 0x12:
        write_vector(transform((command >> 17) & 3, vector((command >> 15) & 3), (command >> 13) & 3));
        break;
    case 0x28: {
        const auto input = ir();
        write_vector({input[0] * input[0], input[1] * input[1], input[2] * input[2]});
        break;
    }
    case 0x2d: case 0x2e: {
        auto sum = data_[17] + data_[18] + data_[19];
        if (function == 0x2e) sum += data_[16];
        const auto depth = std::int64_t{sum} * signed16(control_[function == 0x2d ? 29 : 30]);
        write_mac0(depth);
        data_[7] = unsigned32(saturate(depth >> 12, 0, 65535, 18));
        break;
    }
    case 0x3d: case 0x3e: {
        const auto input = ir();
        Accumulator result;
        for (unsigned i = 0; i < 3; ++i) {
            const auto base = function == 0x3e ? std::int64_t{signed32(data_[25 + i])} * (std::int64_t{1} << shift_) : 0;
            result[i] = base + std::int64_t{input[i]} * signed16(data_[8]);
        }
        write_vector(result);
        push_color();
        break;
    }
    case 0x10: case 0x2a:
        for (unsigned repeat = 0; repeat < (function == 0x2a ? 3u : 1u); ++repeat) {
            const auto rgb = data_[function == 0x2a ? 20 : 6];
            depth_cue({rgb_component(rgb, 0) << 16, rgb_component(rgb, 1) << 16, rgb_component(rgb, 2) << 16});
            push_color();
        }
        break;
    case 0x11: {
        const auto input = ir();
        depth_cue({input[0] * fixed_one, input[1] * fixed_one, input[2] * fixed_one});
        push_color();
        break;
    }
    case 0x29:
        depth_cue(modulate(data_[6]));
        push_color();
        break;
    case 0x13: case 0x14: case 0x16: case 0x1b: case 0x1c: case 0x1e: case 0x20: case 0x3f: {
        const bool normal = function != 0x14 && function != 0x1c;
        const bool triple = function == 0x16 || function == 0x20 || function == 0x3f;
        const bool cue = function == 0x13 || function == 0x14 || function == 0x16;
        for (unsigned i = 0; i < (triple ? 3u : 1u); ++i) {
            if (normal) write_vector(transform(1, vector(i), 3));
            write_vector(transform(2, ir(), 1));
            if (cue) depth_cue(modulate(data_[6]));
            else if (function != 0x1e && function != 0x20) write_vector(modulate(data_[6]));
            push_color();
        }
        break;
    }
    default:
        control_[31] = old_flags;
        return false;
    }
    if (control_[31] & error_summary_mask) control_[31] |= 1u << 31;
    return true;
}

} // namespace rse::chips
