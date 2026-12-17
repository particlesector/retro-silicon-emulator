// SPDX-License-Identifier: Apache-2.0
#include <rse/audio/ps1_spu_port.hpp>
#include <rse/chips/ps1_gte.hpp>
#include <rse/devices/ps1_cdrom.hpp>
#include <rse/devices/ps1_sio0.hpp>
#include <rse/video/ps1_gpu.hpp>
#include <rse/video/ps1_mdec.hpp>

#include <algorithm>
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
    rse::devices::Ps1Cdrom drive;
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
    drive.clock();
    check(drive.irq() && (drive.read(3) & 31) == 5 && drive.read(1) == 8 && drive.read(1) == 0x40,
          "empty drive GetID completion incorrect");
}

class TestDisc final : public rse::media::Ps1Disc {
public:
    std::span<const rse::media::DiscTrack> tracks() const override { return tracks_; }
    unsigned leadout() const override { return 8; }
    rse::media::DiscRegion region() const override { return rse::media::DiscRegion::north_america; }
    bool read_sector(unsigned lba, rse::media::DiscSector& output) override {
        if (lba >= leadout()) return false;
        output = {};
        output.bytes[12] = 0;
        output.bytes[13] = 2;
        output.bytes[14] = static_cast<std::uint8_t>(lba);
        output.bytes[15] = 2;
        output.bytes[24] = static_cast<std::uint8_t>(lba);
        output.bytes[25] = 0x22;
        output.bytes[26] = 0x33;
        output.bytes[27] = 0x44;
        return true;
    }
private:
    std::array<rse::media::DiscTrack, 1> tracks_{{{1, 0, 0, false}}};
};

void disc_commands() {
    TestDisc disc;
    rse::devices::Ps1Cdrom drive(&disc);
    const auto wait = [&](unsigned ticks) {
        for (unsigned i = 0; i < ticks; ++i) drive.clock();
    };
    const auto command = [&](std::uint8_t op, std::initializer_list<std::uint8_t> params) {
        drive.write(0, 0);
        for (const auto param : params) drive.write(2, param);
        drive.write(1, op);
        wait(24'999);
        check(!drive.irq(), "CD command IRQ arrived early");
        wait(1);
        drive.write(0, 1);
        check(drive.irq() && (drive.read(3) & 7) == 3, "CD command lacked INT3 acknowledgement");
    };
    const auto ack = [&] {
        drive.write(0, 1);
        drive.write(3, 7);
    };
    drive.write(0, 1);
    drive.write(2, 31);
    command(0x13, {});
    check(drive.read(1) == 2 && drive.read(1) == 1 && drive.read(1) == 1, "CD track table incorrect");
    ack();
    command(0x02, {0, 2, 3});
    ack();
    command(0x06, {});
    ack();
    wait(120'035);
    check(!drive.irq() && !drive.dma_request(), "CD seek completed early");
    wait(1);
    check((drive.read(3) & 7) == 1 && drive.sectors_read() == 1 && !drive.dma_request(),
          "CD sector IRQ or FIFO gating incorrect");
    drive.write(0, 0);
    drive.write(3, 0x80);
    check(drive.dma_request() && drive.dma_read() == 0x44332203, "CD data FIFO used the wrong LBA or offset");
    ack();
    wait(451'584);
    check(drive.sectors_read() == 2 && drive.dma_read() == 0, "new sector overwrote an outstanding DMA buffer");
    drive.write(0, 0);
    drive.write(3, 0);
    drive.write(3, 0x80);
    check(drive.dma_read() == 0x44332204, "CD sequential read did not advance to the next sector");
}

void movie_decode() {
    rse::video::Ps1Mdec mdec;
    check(mdec.status() == 0x80040000, "MDEC reset status incorrect");
    mdec.write_control(0x60000000);
    mdec.write_command(0x60000000); // Load a scale matrix with only the DC row enabled.
    for (unsigned i = 0; i < 32; ++i)
        mdec.write_command(i < 4 ? 0x40004000 : 0);
    mdec.write_command(0x28000001); // One word, unsigned 8-bit monochrome.
    mdec.write_command(0xfe000020); // DC=32, q=0, then EOB.
    for (unsigned tick = 0; tick < 447; ++tick) mdec.clock();
    check(!mdec.dma_out(), "MDEC exposed output before the decode interval elapsed");
    mdec.clock();
    check(mdec.dma_out(), "MDEC did not assert output DMA request");
    for (unsigned i = 0; i < 16; ++i)
        check(mdec.read_data() == 0x84848484, "MDEC monochrome IDCT reference mismatch");
    check(!mdec.dma_out(), "MDEC emitted extra monochrome words");

    mdec.write_command(0x30000006); // Six neutral blocks, unsigned RGB24.
    for (unsigned i = 0; i < 6; ++i) mdec.write_command(0xfe000000);
    for (unsigned tick = 0; tick < 448 * 6; ++tick) mdec.clock();
    for (unsigned i = 0; i < 192; ++i)
        check(mdec.dma_out() && mdec.read_data() == 0x80808080, "MDEC RGB24 neutral block reference mismatch");
    check(!mdec.dma_out(), "MDEC emitted extra RGB24 words");
    mdec.write_control(0x80000000);
    check(mdec.status() == 0x80040000, "MDEC command reset did not discard the FIFOs");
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

void stereo_mixer() {
    using Spu = rse::audio::Ps1SpuPort;
    const auto run = [](unsigned pitch, bool echo) {
        Spu spu;
        const auto write = [&](unsigned address, std::uint16_t value) { spu.write(address, value, 0xffff); };
        write(0x1a6, 0x200);
        spu.dma_write(0x27100300); // End/repeat, alternating sample amplitudes.
        for (unsigned word = 0; word < 3; ++word) spu.dma_write(0x27102710);
        write(0x180, 0x3fff);
        write(0x182, 0x3fff);
        write(0, 0x3fff);
        write(2, 0x2000);
        write(4, static_cast<std::uint16_t>(pitch));
        write(6, 0x200);
        write(8, 0x000f);
        write(10, 0);
        write(14, 0x200);
        if (echo) {
            write(0x1a2, 0x400);
            write(0x184, 0x7fff);
            write(0x198, 1);
            write(0x1dc, 1);
            write(0x1d4, 1);
            write(0x1c4, 0x7fff);
            write(0x1c8, 0x7fff);
            write(0x1fc, 0x7fff);
            write(0x1f4, 1);
            write(0x1f8, 1);
        }
        write(0x1aa, echo ? 0xc080 : 0xc000);
        write(0x188, 1);
        std::array<Spu::Stereo, 64> pcm{};
        for (auto& sample : pcm) sample = spu.sample();
        check(pcm[0] == Spu::Stereo{} && spu.read(12) > 0, "SPU attack envelope");
        write(0x18c, 1);
        for (unsigned i = 0; i < 32; ++i) (void)spu.sample();
        check(spu.read(12) == 0, "SPU release envelope");
        return pcm;
    };
    const auto normal = run(4096, false);
    check(normal == run(4096, false), "SPU nondeterministic PCM");
    check(std::ranges::any_of(normal, [](auto s) { return s[0] > 1000 && s[1] > 0 && s[1] < s[0]; }),
          "SPU ADPCM stereo gain or Gaussian playback");
    check(normal != run(2048, false), "SPU pitch had no effect");
    check(normal != run(4096, true), "SPU reverb routing had no effect");
}

void cd_audio() {
    class AudioDisc final : public rse::media::Ps1Disc {
    public:
        explicit AudioDisc(bool xa) : xa_(xa) { track_[0].audio = !xa; }
        std::span<const rse::media::DiscTrack> tracks() const override { return track_; }
        unsigned leadout() const override { return 4; }
        rse::media::DiscRegion region() const override { return rse::media::DiscRegion::north_america; }
        bool read_sector(unsigned, rse::media::DiscSector& sector) override {
            sector = {};
            sector.audio = !xa_;
            if (xa_) {
                sector.bytes[15] = 2;
                sector.bytes[18] = 0x64;
                sector.bytes[19] = 1;
                for (unsigned group = 0; group < 18; ++group)
                    std::fill_n(sector.bytes.begin() + 40 + group * 128, 112, std::uint8_t{0x21});
            } else {
                for (unsigned i = 0; i < 2352; i += 4) {
                    sector.bytes[i] = 0x12;
                    sector.bytes[i + 1] = 0x34;
                    sector.bytes[i + 2] = 0xed;
                    sector.bytes[i + 3] = 0xcc;
                }
            }
            return true;
        }
    private:
        bool xa_;
        std::array<rse::media::DiscTrack, 1> track_{{{1, 0, 0, false}}};
    };
    const auto run = [](bool xa) {
        AudioDisc disc(xa);
        rse::devices::Ps1Cdrom cd(&disc);
        const auto wait = [&](unsigned count) { for (unsigned i = 0; i < count; ++i) cd.clock(); };
        const auto ack = [&] { cd.write(0, 1); cd.write(3, 7); cd.write(0, 0); };
        if (xa) {
            cd.write(2, 0x40);
            cd.write(1, 0x0e);
            wait(25000);
            ack();
        }
        cd.write(1, xa ? 6 : 3);
        wait(25000);
        ack();
        wait(451583);
        check(cd.audio_sample() == rse::devices::Ps1Cdrom::Stereo{}, "CD audio arrived before sector cadence");
        wait(1);
        std::array<rse::devices::Ps1Cdrom::Stereo, 256> output{};
        for (auto& sample : output) sample = cd.audio_sample();
        return output;
    };
    const auto cdda = run(false);
    check(cdda.front() == rse::devices::Ps1Cdrom::Stereo{0x1234, -0x1234}, "CD-DA stereo sample order");
    const auto xa = run(true);
    check(xa == run(true) && std::ranges::any_of(xa, [](auto s) { return s[0] > 1000 && s[1] > s[0]; }),
          "XA stereo decode or resampling");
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
        disc_commands();
        movie_decode();
        sound_ram_port();
        stereo_mixer();
        cd_audio();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
