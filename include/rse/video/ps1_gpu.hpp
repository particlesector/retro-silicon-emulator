// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace rse::video {

struct Ps1Scanout {
    unsigned width{}, height{};
    // Packed 8-bit RGB, top to bottom.
    std::vector<std::uint8_t> rgb;
};

class Ps1Gpu {
public:
    static constexpr unsigned width = 1024;
    static constexpr unsigned height = 512;

    Ps1Gpu();
    void reset();
    void write_gp0(std::uint32_t word);
    void write_gp1(std::uint32_t word);
    [[nodiscard]] std::uint32_t read_gp0();
    [[nodiscard]] std::uint32_t status() const;
    [[nodiscard]] bool dma_request() const;
    [[nodiscard]] bool irq() const { return irq_; }

    struct Signals {
        unsigned dots{};
        bool hblank_started{};
        bool hblank{};
        bool vblank_started{};
        bool vblank{};
    };
    // Advance one 33.8688 MHz board clock. Signal edges are emitted once.
    [[nodiscard]] Signals clock();
    [[nodiscard]] std::uint64_t frames() const { return frames_; }
    [[nodiscard]] std::span<const std::uint16_t> vram() const { return vram_; }
    // Snapshot the visible display area from VRAM at the current clock.
    [[nodiscard]] Ps1Scanout scanout() const;

private:
    enum class Transfer { none, upload, download };
    struct Point { int x{}, y{}; };
    struct Vertex {
        Point p;
        std::uint32_t color{};
        unsigned u{}, v{};
    };
    struct TransferState {
        unsigned x{}, y{}, w{}, h{}, index{};
    };

    void clear_command();
    void reset_registers();
    void execute_packet();
    void draw_polygon();
    void draw_rectangle();
    void draw_line(Vertex first, Vertex second, bool shaded);
    void triangle(Vertex a, Vertex b, Vertex c, unsigned clut, bool textured, bool shaded);
    void plot(int x, int y, std::uint32_t color, unsigned u, unsigned v, unsigned clut,
              bool textured, bool dither);
    void store(unsigned x, unsigned y, std::uint16_t value);
    [[nodiscard]] std::uint16_t pixel(unsigned x, unsigned y) const;
    [[nodiscard]] std::uint16_t texel(unsigned u, unsigned v, unsigned clut) const;
    [[nodiscard]] Point vertex(std::uint32_t word) const;
    [[nodiscard]] unsigned dot_divider() const;
    [[nodiscard]] bool in_hblank() const;
    [[nodiscard]] bool in_vblank() const;
    [[nodiscard]] unsigned interlace_stride() const;

    std::vector<std::uint16_t> vram_;
    std::array<std::uint32_t, 12> packet_{};
    unsigned packet_size_{}, packet_length_{};
    unsigned opcode_{};
    bool polyline_{}, polyline_color_pending_{};
    Vertex polyline_last_{};
    std::uint32_t polyline_color_{};
    Transfer transfer_{};
    TransferState image_{};
    std::uint32_t read_latch_{};
    unsigned draw_mode_{}, texture_window_{}, draw_start_{}, draw_end_{}, draw_offset_{}, mask_{};
    unsigned dma_direction_{}, display_start_{}, horizontal_range_{}, vertical_range_{}, display_mode_{};
    bool display_disabled_{}, irq_{}, texture_disable_allowed_{};
    unsigned horizontal_clock_{}, line_{}, clock_fraction_{}, dot_phase_{};
    std::uint64_t frames_{};
    bool field_{};
};

} // namespace rse::video
