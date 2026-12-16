// SPDX-License-Identifier: Apache-2.0
#include <rse/audio/ps1_spu_port.hpp>
#include <rse/chips/ps1_gte.hpp>
#include <rse/devices/ps1_cdrom.hpp>
#include <rse/devices/ps1_sio0.hpp>
#include <rse/video/ps1_gpu.hpp>

#include <initializer_list>
#include <iostream>
#include <stdexcept>

namespace {
using rse::video::Ps1Gpu;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void send(Ps1Gpu& gpu, std::initializer_list<std::uint32_t> words) {
    for (auto word : words) gpu.write_gp0(word);
}

constexpr std::uint32_t xy(unsigned x, unsigned y) { return x | (y << 16); }

std::uint16_t pixel(const Ps1Gpu& gpu, unsigned x, unsigned y) {
    return gpu.vram()[y * Ps1Gpu::width + x];
}

void transfers() {
    Ps1Gpu gpu;
    check(gpu.status() == 0x14802000, "incorrect GPU reset status");
    send(gpu, {0xa0000000, xy(1023, 511), xy(3, 1), 0x92345678, 0xcafeabcd});
    check(pixel(gpu, 1023, 511) == 0x5678 && pixel(gpu, 0, 511) == 0x9234
          && pixel(gpu, 1, 511) == 0xabcd && pixel(gpu, 2, 511) == 0,
          "VRAM upload lost wrapping or wrote odd padding");
    send(gpu, {0xe6000002, 0x80000000, xy(1023, 511), xy(0, 511), xy(3, 1)});
    check(pixel(gpu, 0, 511) == 0x9234 && pixel(gpu, 1, 511) == 0xabcd
          && pixel(gpu, 2, 511) == 0xabcd, "VRAM copy did not honor mask bits");
    gpu.write_gp1(0x04000003);
    send(gpu, {0xc0000000, xy(1023, 511), xy(3, 1)});
    check(gpu.dma_request() && (gpu.status() & (1 << 27)), "VRAM download did not assert DREQ");
    check(gpu.read_gp0() == 0x92345678 && gpu.read_gp0() == 0x0000abcd
          && !gpu.dma_request(), "VRAM download words or completion incorrect");
    gpu.write_gp1(0);
    check(pixel(gpu, 1023, 511) == 0x5678 && gpu.status() == 0x14802000,
          "GP1 reset lost VRAM or failed to restore registers");
}

void drawing() {
    Ps1Gpu gpu;
    send(gpu, {0xe4000000 | 1023 | (511 << 10), 0xe1000200});
    send(gpu, {0x30808080, xy(0, 0), 0x00808080, xy(4, 0), 0x00808080, xy(0, 4)});
    check(pixel(gpu, 0, 0) == 0x3def && pixel(gpu, 1, 0) == 0x4210 && pixel(gpu, 3, 1) == 0,
          "triangle coverage or dithering incorrect");
    send(gpu, {0xa0000000, xy(64, 0), xy(1, 1), 1,
               0xa0000000, xy(17, 1), xy(1, 1), 0x801f,
               0xe1000021, 0x6d000000, xy(5, 0), 65u << 16});
    check(pixel(gpu, 5, 0) == 0x801f, "4-bit texture palette lookup incorrect");
    send(gpu, {0x6d000000, xy(6, 0), (65u << 16) | 1,
               0x6e808080, xy(0, 0), 65u << 16});
    check(pixel(gpu, 6, 0) == 0, "zero texel was opaque");
    check(pixel(gpu, 0, 0) == 0xbdff, "semitransparent modulated texel did not add then saturate");
    send(gpu, {0xe6000002, 0x6800ff00, xy(5, 0)});
    check(pixel(gpu, 5, 0) == 0x801f, "mask test failed for a drawing primitive");
}

void scanout() {
    Ps1Gpu gpu;
    gpu.write_gp1(0x06000000 | (552 << 12) | 512);
    gpu.write_gp1(0x07000000 | (3 << 10) | 1);
    gpu.write_gp1(0x03000000);
    send(gpu, {0xa0000000, xy(0, 0), xy(4, 1), 0x03e0001f, 0x00007c00});
    const auto frame = gpu.scanout();
    check(frame.width == 4 && frame.height == 2, "incorrect scanout dimensions");
    check(frame.rgb[0] == 255 && frame.rgb[4] == 255 && frame.rgb[8] == 255,
          "scanout channel conversion incorrect");
    std::uint64_t tick = 0;
    unsigned hblank = 0, vblank = 0;
    while (tick < 6500) {
        ++tick;
        auto signals = gpu.clock();
        hblank += signals.hblank_started;
        if (signals.vblank_started) {
            check(tick == 6459, "NTSC vblank did not start on the programmed line");
            ++vblank;
        }
    }
    check(hblank == 3 && vblank == 1 && gpu.frames() == 1, "incorrect display blanking edges");

    gpu.reset();
    gpu.write_gp1(0x06000000 | (532 << 12) | 512);
    gpu.write_gp1(0x07000000 | (2 << 10) | 1);
    gpu.write_gp1(0x08000018); // PAL, packed 24-bit RGB.
    gpu.write_gp1(0x03000000);
    send(gpu, {0xa0000000, xy(0, 0), xy(3, 1), 0x44332211, 0x00006655});
    const auto pal_frame = gpu.scanout();
    const std::vector<std::uint8_t> packed{0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    check(pal_frame.width == 2 && pal_frame.height == 1 && pal_frame.rgb == packed,
          "24-bit scanout crossed a VRAM word boundary incorrectly");
    for (unsigned pal_tick = 0; pal_tick < 4336; ++pal_tick)
        check(!gpu.clock().vblank_started, "PAL vblank triggered too early");
    check(gpu.clock().vblank_started, "PAL vblank did not follow the programmed range");
}

void geometry() {
    rse::chips::Ps1Gte gte;
    gte.write_control(0, 0x1000);
    gte.write_control(2, 0x1000);
    gte.write_control(4, 0x1000);
    gte.write_control(26, 0x100);
    gte.write_data(0, xy(20, 40));
    gte.write_data(1, 512);
    check(gte.execute(0x80001), "RTPS was rejected");
    check(gte.read_data(9) == 20 && gte.read_data(11) == 512 && gte.read_data(19) == 512
          && gte.read_data(14) == xy(10, 20) && gte.read_control(31) == 0, "identity RTPS result incorrect");
    gte.write_data(1, 0);
    check(gte.execute(0x80001) && gte.read_control(31) == 0x80020000, "divide overflow flags incorrect");
    gte.write_data(12, xy(0, 0));
    gte.write_data(13, xy(4, 0));
    gte.write_data(14, xy(0, 3));
    check(gte.execute(6) && gte.read_data(24) == 12 && gte.read_control(31) == 0, "NCLIP result incorrect");
    gte.write_data(9, 0xffff8000u);
    gte.write_data(10, 2);
    gte.write_data(11, 3);
    check(gte.execute(0x28) && gte.read_data(9) == 32767 && gte.read_data(10) == 4
          && gte.read_data(11) == 9 && gte.read_control(31) == 0x81000000, "SQR saturation flags incorrect");
    gte.write_data(30, 0xfff00000);
    gte.write_data(28, 0x7c1f);
    check(gte.read_data(31) == 12 && gte.read_data(9) == 3968 && gte.read_data(29) == 0x7c1f,
          "GTE register aliases or leading-bit count incorrect");
    gte.write_data(8, 2048);
    gte.write_data(9, 1024);
    gte.write_data(10, 2048);
    gte.write_data(11, 4096);
    gte.write_data(6, 0x99000000);
    check(gte.execute(0x8003d) && gte.read_data(22) == 0x99804020
          && gte.read_control(31) == 0, "GTE interpolation color FIFO incorrect");
}

void controller() {
    rse::devices::Ps1Sio0 pad;
    pad.write_mode(13);
    pad.write_reload(0x88);
    pad.set_buttons(0x4040);
    pad.write_control(0x1003);
    const auto exchange = [&](std::uint8_t tx, unsigned expected, bool ack) {
        pad.write_data(tx);
        for (unsigned i = 0; i < 1087; ++i) pad.clock();
        check(!(pad.status() & 2), "SIO returned a byte before baud clocks elapsed");
        pad.clock();
        check((pad.status() & 2) && (pad.read_data() & 255) == expected, "digital pad reply incorrect");
        for (unsigned i = 0; i < 449; ++i) pad.clock();
        check(!pad.irq(), "SIO ACK IRQ was early");
        pad.clock();
        check(pad.irq() == ack, "SIO ACK IRQ missing or spurious");
        for (unsigned i = 0; i < 68; ++i) pad.clock();
        pad.write_control(0x1013);
        check(!pad.irq(), "SIO IRQ acknowledgement failed");
    };
    exchange(0x01, 0xff, true);
    exchange(0x42, 0x41, true);
    exchange(0, 0x5a, true);
    exchange(0, 0xbf, true);
    exchange(0, 0xbf, false);
    pad.write_control(0);
    pad.write_control(0x3003);
    exchange(0x01, 0xff, false);
}

void empty_cdrom() {
    rse::devices::Ps1EmptyCdrom drive;
    drive.write(0, 1);
    drive.write(2, 0x1f);
    drive.write(0, 0);
    drive.write(1, 0x1a);
    check((drive.read(0) & 0x80) && !drive.irq(), "CD command did not defer its reply");
    for (unsigned tick = 0; tick < 25'000; ++tick) drive.clock();
    drive.write(0, 1);
    check(drive.irq() && (drive.read(3) & 31) == 3 && drive.read(1) == 0,
          "empty drive GetID acknowledgement incorrect");
    for (unsigned tick = 0; tick < 19'000; ++tick) drive.clock();
    check((drive.read(3) & 31) == 3, "CD completion overwrote unacknowledged response");
    drive.write(3, 0x1f);
    check(!drive.irq(), "CD acknowledgement did not lower IRQ output");
    drive.clock();
    check(drive.irq() && (drive.read(3) & 31) == 5 && drive.read(1) == 8 && drive.read(1) == 0x40,
          "empty drive GetID completion incorrect");
}

void sound_ram_port() {
    rse::audio::Ps1SpuPort spu;
    spu.write(0x1a6, 0xffff, 0xffff);
    spu.write(0x1a8, 0x1234, 0xffff);
    spu.write(0x1a8, 0xabcd, 0xffff);
    spu.write(0x1aa, 0x0010, 0xffff);
    spu.write(0x1a6, 0xffff, 0xffff);
    spu.write(0x1aa, 0x0030, 0xffff);
    check(spu.dma_request(false) && !spu.dma_request(true) && spu.dma_read() == 0xabcd1234,
          "SPU manual upload or DMA readback incorrect");
    spu.write(0x1a4, 0, 0xffff);
    spu.write(0x1aa, 0x8060, 0xffff);
    spu.dma_write(0xfedc9876); // Last two halfwords before wrap.
    check(!spu.irq(), "SPU IRQ fired before the configured address");
    spu.dma_write(0x44332211);
    check(spu.irq() && (spu.read(0x1ae) & 0x40), "SPU RAM transfer did not raise IRQ");
    spu.write(0x1aa, 0x0030, 0xffff);
    spu.write(0x1a6, 0, 0xffff);
    check(!spu.irq() && spu.dma_read() == 0x44332211, "SPU address wrap or IRQ acknowledgement incorrect");
}
}

int main() {
    try {
        transfers();
        drawing();
        scanout();
        geometry();
        controller();
        empty_cdrom();
        sound_ram_port();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
