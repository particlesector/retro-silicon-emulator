// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>

namespace rse::chips {

// Register and arithmetic model of the PlayStation geometry coprocessor.
class Ps1Gte {
public:
    void reset();
    [[nodiscard]] std::uint32_t read_data(unsigned index) const;
    [[nodiscard]] std::uint32_t read_control(unsigned index) const;
    void write_data(unsigned index, std::uint32_t value);
    void write_control(unsigned index, std::uint32_t value);
    // Execute one command. A reserved function returns false.
    bool execute(std::uint32_t command);

private:
    using Vector = std::array<std::int32_t, 3>;
    using Accumulator = std::array<std::int64_t, 3>;

    [[nodiscard]] Vector vector(unsigned index) const;
    [[nodiscard]] Vector ir() const;
    [[nodiscard]] std::int32_t coefficient(unsigned matrix, unsigned row, unsigned column) const;
    Accumulator transform(unsigned matrix, const Vector& input, unsigned translation);
    [[nodiscard]] std::int64_t truncate_accumulator(unsigned axis, std::int64_t value);
    std::int32_t saturate(std::int64_t value, int low, int high, unsigned flag);
    void write_vector(const Accumulator& values);
    void write_mac0(std::int64_t value);
    void push_color();
    void push_xy(std::uint32_t xy);
    void project(unsigned index, bool last);
    void depth_cue(const Accumulator& base);
    [[nodiscard]] Accumulator modulate(std::uint32_t rgb) const;
    unsigned perspective_ratio(unsigned depth);

    std::array<std::uint32_t, 32> data_{};
    std::array<std::uint32_t, 32> control_{};
    unsigned shift_{};
    bool positive_limit_{};
};

} // namespace rse::chips
