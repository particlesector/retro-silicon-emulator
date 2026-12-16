// SPDX-License-Identifier: Apache-2.0
#include <rse/video/ps1_gpu.hpp>

#include <algorithm>
#include <array>
#include <cstdlib>

namespace rse::video {
namespace {
constexpr unsigned x_mask = Ps1Gpu::width - 1;
constexpr unsigned y_mask = Ps1Gpu::height - 1;
constexpr unsigned mask_bit = 0x8000;
constexpr std::array dither_matrix{
    -4, 0, -3, 1, 2, -2, 3, -1, -3, 1, -4, 0, 3, -1, 2, -2,
};

constexpr int signed11(unsigned value) {
    return static_cast<int>((value & 0x7ffu) ^ 0x400u) - 0x400;
}

unsigned transfer_size(unsigned value, unsigned mask) {
    return ((value - 1) & mask) + 1;
}

unsigned packet_length(unsigned opcode) {
    if (opcode == 2) return 3;
    if (opcode >= 0x20 && opcode < 0x40) {
        const unsigned vertices = (opcode & 8) ? 4 : 3;
        return 1 + vertices * (1 + ((opcode >> 2) & 1)) + ((opcode & 16) ? vertices - 1 : 0);
    }
    if (opcode >= 0x40 && opcode < 0x60) return (opcode & 16) ? 4 : 3;
    if (opcode >= 0x60 && opcode < 0x80)
        return 2 + ((opcode >> 2) & 1) + ((opcode & 0x18) == 0 ? 1 : 0);
    if (opcode >= 0x80 && opcode < 0xa0) return 4;
    if (opcode >= 0xa0 && opcode < 0xe0) return 3;
    return 1;
}

std::uint16_t bgr555(unsigned rgb) {
    return static_cast<std::uint16_t>(((rgb >> 3) & 31) | ((rgb >> 6) & 0x3e0)
                                      | ((rgb >> 9) & 0x7c00));
}

unsigned channel(unsigned value, unsigned index) {
    return (value >> (index * 8)) & 255;
}

unsigned interpolate(unsigned a, unsigned b, unsigned c, int wa, int wb, int wc, int area) {
    return static_cast<unsigned>((static_cast<std::int64_t>(a) * wa
        + static_cast<std::int64_t>(b) * wb + static_cast<std::int64_t>(c) * wc) / area);
}
}

Ps1Gpu::Ps1Gpu() : vram_(width * height) {
    reset();
}

void Ps1Gpu::reset() {
    std::ranges::fill(vram_, std::uint16_t{});
    horizontal_clock_ = line_ = clock_fraction_ = dot_phase_ = 0;
    frames_ = 0;
    field_ = false;
    reset_registers();
}

void Ps1Gpu::reset_registers() {
    clear_command();
    draw_mode_ = texture_window_ = draw_start_ = draw_end_ = draw_offset_ = mask_ = 0;
    dma_direction_ = display_start_ = display_mode_ = read_latch_ = 0;
    horizontal_range_ = (0xc00u << 12) | 0x200u;
    vertical_range_ = (0x100u << 10) | 0x10u;
    display_disabled_ = true;
    irq_ = texture_disable_allowed_ = false;
}

void Ps1Gpu::clear_command() {
    packet_size_ = packet_length_ = opcode_ = 0;
    polyline_ = polyline_color_pending_ = false;
    transfer_ = Transfer::none;
    image_ = {};
}

std::uint16_t Ps1Gpu::pixel(unsigned x, unsigned y) const {
    return vram_[(y & y_mask) * width + (x & x_mask)];
}

void Ps1Gpu::store(unsigned x, unsigned y, std::uint16_t value) {
    auto& destination = vram_[(y & y_mask) * width + (x & x_mask)];
    if ((mask_ & 2) && (destination & mask_bit)) return;
    destination = static_cast<std::uint16_t>(value | ((mask_ & 1) ? mask_bit : 0));
}

void Ps1Gpu::write_gp0(std::uint32_t word) {
    if (transfer_ == Transfer::upload) {
        for (unsigned shift : {0u, 16u}) {
            const auto i = image_.index++;
            store(image_.x + i % image_.w, image_.y + i / image_.w, static_cast<std::uint16_t>(word >> shift));
            if (image_.index == image_.w * image_.h) {
                transfer_ = Transfer::none;
                break;
            }
        }
        return;
    }
    if (polyline_) {
        if (!polyline_color_pending_ && (word & 0xf000f000u) == 0x50005000u) {
            polyline_ = false;
            return;
        }
        const bool shaded = (opcode_ & 16) != 0;
        if (shaded && !polyline_color_pending_) {
            polyline_color_ = word;
            polyline_color_pending_ = true;
            return;
        }
        const Vertex next{vertex(word), shaded ? polyline_color_ : polyline_last_.color};
        draw_line(polyline_last_, next, shaded);
        polyline_last_ = next;
        polyline_color_pending_ = false;
        return;
    }
    if (!packet_size_) {
        opcode_ = word >> 24;
        packet_length_ = packet_length(opcode_);
    }
    packet_[packet_size_++] = word;
    if (packet_size_ == packet_length_) {
        execute_packet();
        packet_size_ = 0;
    }
}

std::uint32_t Ps1Gpu::read_gp0() {
    if (transfer_ != Transfer::download) return read_latch_;
    std::uint32_t result = 0;
    for (unsigned shift : {0u, 16u}) {
        const auto i = image_.index++;
        result |= std::uint32_t{pixel(image_.x + i % image_.w, image_.y + i / image_.w)} << shift;
        if (image_.index == image_.w * image_.h) {
            transfer_ = Transfer::none;
            break;
        }
    }
    return read_latch_ = result;
}

void Ps1Gpu::execute_packet() {
    const unsigned command = packet_[0];
    if (opcode_ >= 0x20 && opcode_ < 0x40) {
        draw_polygon();
    } else if (opcode_ >= 0x40 && opcode_ < 0x60) {
        const bool shaded = (opcode_ & 16) != 0;
        const Vertex first{vertex(packet_[1]), command};
        const Vertex second{vertex(packet_[shaded ? 3 : 2]), shaded ? packet_[2] : command};
        draw_line(first, second, shaded);
        polyline_ = (opcode_ & 8) != 0;
        polyline_last_ = second;
    } else if (opcode_ >= 0x60 && opcode_ < 0x80) {
        draw_rectangle();
    } else if (opcode_ >= 0x80 && opcode_ < 0xa0) {
        const unsigned w = transfer_size(packet_[3], x_mask);
        const unsigned h = transfer_size(packet_[3] >> 16, y_mask);
        const unsigned sx = packet_[1] & x_mask, sy = (packet_[1] >> 16) & y_mask;
        const unsigned dx = packet_[2] & x_mask, dy = (packet_[2] >> 16) & y_mask;
        // The copy engine reads a block before writing that same block.
        std::array<std::uint16_t, 128> block;
        for (unsigned y = 0; y < h; ++y) {
            for (unsigned base = 0; base < w; base += static_cast<unsigned>(block.size())) {
                const unsigned count = std::min(w - base, static_cast<unsigned>(block.size()));
                for (unsigned x = 0; x < count; ++x) block[x] = pixel(sx + base + x, sy + y);
                for (unsigned x = 0; x < count; ++x) store(dx + base + x, dy + y, block[x]);
            }
        }
    } else if (opcode_ >= 0xa0 && opcode_ < 0xe0) {
        image_ = {packet_[1] & x_mask, (packet_[1] >> 16) & y_mask,
                  transfer_size(packet_[2], x_mask), transfer_size(packet_[2] >> 16, y_mask), 0};
        transfer_ = opcode_ < 0xc0 ? Transfer::upload : Transfer::download;
    } else {
        switch (opcode_) {
        case 2: {
            const auto x = packet_[1] & 0x3f0, y = (packet_[1] >> 16) & y_mask;
            const auto w = ((packet_[2] & x_mask) + 15) & ~15u, h = (packet_[2] >> 16) & y_mask;
            const auto color = bgr555(command);
            for (unsigned row = 0; row < h; ++row)
                for (unsigned col = 0; col < w; ++col)
                    vram_[((y + row) & y_mask) * width + ((x + col) & x_mask)] = color;
            break;
        }
        case 0x1f: irq_ = true; break;
        case 0xe1: draw_mode_ = command & (texture_disable_allowed_ ? 0x3fffu : 0x37ffu); break;
        case 0xe2: texture_window_ = command & 0xfffff; break;
        case 0xe3: draw_start_ = command & 0x7ffff; break;
        case 0xe4: draw_end_ = command & 0x7ffff; break;
        case 0xe5: draw_offset_ = command & 0x3fffff; break;
        case 0xe6: mask_ = command & 3; break;
        default: break;
        }
    }
}

Ps1Gpu::Point Ps1Gpu::vertex(std::uint32_t word) const {
    return {signed11(word) + signed11(draw_offset_),
            signed11(word >> 16) + signed11(draw_offset_ >> 11)};
}

std::uint16_t Ps1Gpu::texel(unsigned u, unsigned v, unsigned clut) const {
    const unsigned mask_x = (texture_window_ & 31) << 3;
    const unsigned mask_y = ((texture_window_ >> 5) & 31) << 3;
    u = ((u & ~mask_x) | (((texture_window_ >> 10) << 3) & mask_x)) & 255;
    v = ((v & ~mask_y) | (((texture_window_ >> 15) << 3) & mask_y)) & 255;
    const unsigned page_x = (draw_mode_ & 15) * 64, page_y = (draw_mode_ & 16) * 16;
    const unsigned clut_x = (clut & 63) * 16, clut_y = (clut >> 6) & y_mask;
    switch ((draw_mode_ >> 7) & 3) {
    case 0:
        return pixel(clut_x + ((pixel(page_x + u / 4, page_y + v) >> ((u & 3) * 4)) & 15), clut_y);
    case 1:
        return pixel(clut_x + ((pixel(page_x + u / 2, page_y + v) >> ((u & 1) * 8)) & 255), clut_y);
    default:
        return pixel(page_x + u, page_y + v);
    }
}

void Ps1Gpu::plot(int x, int y, std::uint32_t color, unsigned u, unsigned v, unsigned clut,
                  bool textured, bool dither) {
    const auto ux = static_cast<unsigned>(x), uy = static_cast<unsigned>(y);
    if (ux < (draw_start_ & x_mask) || ux > (draw_end_ & x_mask)
        || uy < (draw_start_ >> 10) || uy > (draw_end_ >> 10)) return;
    const auto source = textured ? texel(u, v, clut) : std::uint16_t{};
    if (textured && !source) return;
    const bool semi = (opcode_ & 2) && (!textured || (source & mask_bit));
    const auto background = semi ? pixel(ux, uy) : std::uint16_t{};
    const bool raw = textured && (opcode_ & 1);
    const auto adjustment = dither && !raw ? dither_matrix[(uy & 3) * 4 + (ux & 3)] : 0;
    unsigned result = source & mask_bit;
    for (unsigned i = 0; i < 3; ++i) {
        const auto tex = (source >> (i * 5)) & 31;
        const int rgb = static_cast<int>(textured ? (tex * channel(color, i)) >> 4 : channel(color, i));
        int fg = raw ? tex : std::clamp(rgb + adjustment, 0, 255) >> 3;
        if (semi) {
            const int bg = (background >> (i * 5)) & 31;
            switch ((draw_mode_ >> 5) & 3) {
            case 0: fg = (bg >> 1) + (fg >> 1); break;
            case 1: fg = std::min(31, bg + fg); break;
            case 2: fg = std::max(0, bg - fg); break;
            case 3: fg = std::min(31, bg + (fg >> 2)); break;
            }
        }
        result |= static_cast<unsigned>(fg) << (i * 5);
    }
    store(ux, uy, static_cast<std::uint16_t>(result));
}

void Ps1Gpu::draw_polygon() {
    const bool textured = (opcode_ & 4) != 0;
    const bool shaded = (opcode_ & 16) != 0;
    const unsigned count = (opcode_ & 8) ? 4 : 3;
    std::array<Vertex, 4> vertices{};
    unsigned clut = 0, index = 0;
    for (unsigned i = 0; i < count; ++i) {
        auto& v = vertices[i];
        v.color = shaded ? packet_[index++] : packet_[0];
        if (!shaded && i == 0) ++index;
        v.p = vertex(packet_[index++]);
        if (textured) {
            const auto uv = packet_[index++];
            v.u = uv & 255;
            v.v = (uv >> 8) & 255;
            if (!i) clut = uv >> 16;
            if (i == 1) draw_mode_ = (draw_mode_ & ~0x1ffu) | ((uv >> 16) & 0x1ffu);
        }
    }
    const bool use_texture = textured && !(draw_mode_ & 0x800);
    triangle(vertices[0], vertices[1], vertices[2], clut, use_texture, shaded);
    if (count == 4) triangle(vertices[1], vertices[2], vertices[3], clut, use_texture, shaded);
}

void Ps1Gpu::triangle(Vertex a, Vertex b, Vertex c, unsigned clut, bool textured, bool shaded) {
    const auto edge = [](Point p, Point q, Point r) {
        return (q.x - p.x) * (r.y - p.y) - (q.y - p.y) * (r.x - p.x);
    };
    const auto top_left = [](Point p, Point q) {
        return q.y < p.y || (q.y == p.y && q.x > p.x);
    };
    const int x_min = std::min({a.p.x, b.p.x, c.p.x}), x_max = std::max({a.p.x, b.p.x, c.p.x});
    const int y_min = std::min({a.p.y, b.p.y, c.p.y}), y_max = std::max({a.p.y, b.p.y, c.p.y});
    if (x_max - x_min >= 1024 || y_max - y_min >= 512) return;
    int area = edge(a.p, b.p, c.p);
    if (!area) return;
    if (area < 0) {
        std::swap(b, c);
        area = -area;
    }
    const bool ab = top_left(a.p, b.p), bc = top_left(b.p, c.p), ca = top_left(c.p, a.p);
    const bool dither = (draw_mode_ & 0x200) && (shaded || textured);
    for (int y = std::max(y_min, static_cast<int>(draw_start_ >> 10));
         y <= std::min(y_max, static_cast<int>(draw_end_ >> 10)); ++y) {
        for (int x = std::max(x_min, static_cast<int>(draw_start_ & x_mask));
             x <= std::min(x_max, static_cast<int>(draw_end_ & x_mask)); ++x) {
            const int wa = edge(b.p, c.p, {x, y}), wb = edge(c.p, a.p, {x, y}), wc = area - wa - wb;
            if (wa < (bc ? 0 : 1) || wb < (ca ? 0 : 1) || wc < (ab ? 0 : 1)) continue;
            unsigned color = a.color;
            if (shaded) {
                color = 0;
                for (unsigned i = 0; i < 3; ++i)
                    color |= interpolate(channel(a.color, i), channel(b.color, i), channel(c.color, i),
                                         wa, wb, wc, area) << (i * 8);
            }
            plot(x, y, color, interpolate(a.u, b.u, c.u, wa, wb, wc, area),
                 interpolate(a.v, b.v, c.v, wa, wb, wc, area), clut, textured, dither);
        }
    }
}

void Ps1Gpu::draw_rectangle() {
    const auto p = vertex(packet_[1]);
    const bool has_uv = (opcode_ & 4) != 0;
    const bool textured = has_uv && !(draw_mode_ & 0x800);
    const auto uv = has_uv ? packet_[2] : 0;
    const auto size = packet_[has_uv ? 3 : 2];
    constexpr std::array<int, 4> sizes{0, 1, 8, 16};
    const int fixed = sizes[(opcode_ >> 3) & 3];
    const int w = fixed ? fixed : static_cast<int>(size & x_mask);
    const int h = fixed ? fixed : static_cast<int>((size >> 16) & y_mask);
    for (int y = std::max(p.y, static_cast<int>(draw_start_ >> 10));
         y < std::min(p.y + h, static_cast<int>(draw_end_ >> 10) + 1); ++y) {
        for (int x = std::max(p.x, static_cast<int>(draw_start_ & x_mask));
             x < std::min(p.x + w, static_cast<int>(draw_end_ & x_mask) + 1); ++x) {
            const int u = (draw_mode_ & 0x1000) ? p.x - x : x - p.x;
            const int v = (draw_mode_ & 0x2000) ? p.y - y : y - p.y;
            plot(x, y, packet_[0], (uv & 255) + static_cast<unsigned>(u),
                 ((uv >> 8) & 255) + static_cast<unsigned>(v), uv >> 16, textured, false);
        }
    }
}

void Ps1Gpu::draw_line(Vertex first, Vertex second, bool shaded) {
    const int dx = std::abs(second.p.x - first.p.x), dy = std::abs(second.p.y - first.p.y);
    if (dx >= 1024 || dy >= 512) return;
    const int step_x = first.p.x < second.p.x ? 1 : -1;
    const int step_y = first.p.y < second.p.y ? 1 : -1;
    const int length = std::max(dx, dy);
    auto [x, y] = first.p;
    int error = dx - dy;
    for (int n = 0; n <= length; ++n) {
        unsigned color = first.color;
        if (shaded && length) {
            color = 0;
            for (unsigned i = 0; i < 3; ++i)
                color |= interpolate(channel(first.color, i), channel(second.color, i), 0,
                                     length - n, n, 0, length) << (i * 8);
        }
        plot(x, y, color, 0, 0, 0, false, (draw_mode_ & 0x200) != 0);
        const int twice = error * 2;
        if (twice > -dy) { error -= dy; x += step_x; }
        if (twice < dx) { error += dx; y += step_y; }
    }
}

void Ps1Gpu::write_gp1(std::uint32_t word) {
    switch ((word >> 24) & 63) {
    case 0: reset_registers(); break;
    case 1: clear_command(); break;
    case 2: irq_ = false; break;
    case 3: display_disabled_ = (word & 1) != 0; break;
    case 4: dma_direction_ = word & 3; break;
    case 5: display_start_ = word & 0x7fffe; break;
    case 6: horizontal_range_ = word & 0xffffff; break;
    case 7: vertical_range_ = word & 0xfffff; break;
    case 8: display_mode_ = word & 0xff; break;
    case 9:
        texture_disable_allowed_ = (word & 1) != 0;
        if (!texture_disable_allowed_) draw_mode_ &= ~0x800u;
        break;
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17:
    case 0x18: case 0x19: case 0x1a: case 0x1b: case 0x1c: case 0x1d: case 0x1e: case 0x1f:
        switch (word & 7) {
        case 2: read_latch_ = texture_window_; break;
        case 3: read_latch_ = draw_start_; break;
        case 4: read_latch_ = draw_end_; break;
        case 5: read_latch_ = draw_offset_; break;
        default: break;
        }
        break;
    default: break;
    }
}

bool Ps1Gpu::dma_request() const {
    return dma_direction_ == 3 ? transfer_ == Transfer::download
        : dma_direction_ != 0 && transfer_ != Transfer::download;
}

std::uint32_t Ps1Gpu::status() const {
    auto value = (draw_mode_ & 0x7ff) | (mask_ << 11);
    if (!field_) value |= 1u << 13;
    value |= (display_mode_ & 0x80) << 7;
    value |= (draw_mode_ & 0x800) << 4;
    value |= (display_mode_ & 0x40) << 10;
    value |= (display_mode_ & 0x3f) << 17;
    if (display_disabled_) value |= 1u << 23;
    if (irq_) value |= 1u << 24;
    if (dma_request()) value |= 1u << 25;
    if (transfer_ == Transfer::none) value |= 1u << 26;
    if (transfer_ == Transfer::download) value |= 1u << 27;
    else value |= 1u << 28;
    value |= dma_direction_ << 29;
    if (!in_vblank() && ((interlace_stride() == 2 ? field_ : line_ & 1) != 0)) value |= 1u << 31;
    return value;
}

unsigned Ps1Gpu::dot_divider() const {
    constexpr std::array<unsigned, 4> divisors{10, 8, 5, 4};
    return (display_mode_ & 0x40) ? 7 : divisors[display_mode_ & 3];
}

unsigned Ps1Gpu::interlace_stride() const {
    return (display_mode_ & 0x24) == 0x24 ? 2 : 1;
}

bool Ps1Gpu::in_hblank() const {
    return horizontal_clock_ < (horizontal_range_ & 0xfff) || horizontal_clock_ >= (horizontal_range_ >> 12);
}

bool Ps1Gpu::in_vblank() const {
    return line_ < (vertical_range_ & 0x3ff) || line_ >= (vertical_range_ >> 10);
}

Ps1Gpu::Signals Ps1Gpu::clock() {
    const bool old_hblank = in_hblank(), old_vblank = in_vblank();
    const bool pal = (display_mode_ & 8) != 0;
    // These integer clock rates retain fractional video clocks between calls.
    constexpr unsigned cpu_hz = 33'868'800;
    clock_fraction_ += pal ? 53'203'425u : 53'693'175u;
    const auto clocks = clock_fraction_ / cpu_hz;
    clock_fraction_ %= cpu_hz;
    horizontal_clock_ += clocks;
    const unsigned clocks_per_line = pal ? 3406 : 3413;
    if (horizontal_clock_ >= clocks_per_line) {
        horizontal_clock_ -= clocks_per_line;
        if (++line_ >= (pal ? 314u : 263u)) {
            line_ = 0;
            field_ = (display_mode_ & 0x20) && !field_;
        }
    }
    dot_phase_ += clocks;
    const auto divider = dot_divider();
    const unsigned dots = dot_phase_ / divider;
    dot_phase_ %= divider;
    const bool hblank = in_hblank(), vblank = in_vblank();
    if (!old_vblank && vblank) ++frames_;
    return {dots, !old_hblank && hblank, hblank, !old_vblank && vblank, vblank};
}

Ps1Scanout Ps1Gpu::scanout() const {
    if (display_disabled_) return {};
    const auto x1 = horizontal_range_ & 0xfff, x2 = horizontal_range_ >> 12;
    const auto y1 = vertical_range_ & 0x3ff, y2 = vertical_range_ >> 10;
    if (x2 <= x1 || y2 <= y1) return {};
    const auto w = std::min((x2 - x1) / dot_divider(), 640u);
    const auto h = std::min((y2 - y1) * interlace_stride(), height);
    const auto x0 = display_start_ & x_mask, y0 = display_start_ >> 10;
    Ps1Scanout result{w, h, std::vector<std::uint8_t>(w * h * 3)};
    auto output = result.rgb.begin();
    for (unsigned y = 0; y < h; ++y) {
        for (unsigned x = 0; x < w; ++x) {
            if (display_mode_ & 16) {
                for (unsigned i = 0; i < 3; ++i) {
                    const auto byte = x * 3 + i;
                    *output++ = static_cast<std::uint8_t>(pixel(x0 + byte / 2, y0 + y) >> ((byte & 1) * 8));
                }
            } else {
                const auto value = pixel(x0 + x, y0 + y);
                for (unsigned i = 0; i < 3; ++i) {
                    const auto c = (value >> (i * 5)) & 31;
                    *output++ = static_cast<std::uint8_t>((c << 3) | (c >> 2));
                }
            }
        }
    }
    return result;
}
} // namespace rse::video
