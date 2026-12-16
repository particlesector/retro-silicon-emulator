// SPDX-License-Identifier: Apache-2.0
#include <rse/media/ps1_chd.hpp>
#include <rse/systems/ps1/machine.hpp>

#include <algorithm>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
constexpr unsigned frame_size = 2448;
constexpr unsigned hunk_size = 4 * frame_size;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void big_endian(std::vector<std::uint8_t>& bytes, unsigned offset, unsigned size, std::uint64_t value) {
    for (unsigned i = 0; i < size; ++i) {
        bytes.at(offset + size - i - 1) = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
}

void string_at(std::vector<std::uint8_t>& bytes, unsigned offset, std::string_view value) {
    std::ranges::copy(value, bytes.begin() + offset);
}

void make_fixture(const std::filesystem::path& path) {
    // Uncompressed CHD v5. Map entries name physical hunks, with hunk zero
    // reserved for the header, map, and metadata. Track 1 has three pad frames.
    std::vector<std::uint8_t> bytes(4 * hunk_size);
    constexpr unsigned header_size = 124;
    constexpr unsigned metadata = header_size + 3 * 4;
    string_at(bytes, 0, "MComprHD");
    big_endian(bytes, 8, 4, header_size);
    big_endian(bytes, 12, 4, 5);
    big_endian(bytes, 32, 8, 3 * hunk_size);
    big_endian(bytes, 40, 8, header_size);
    big_endian(bytes, 48, 8, metadata);
    big_endian(bytes, 56, 4, hunk_size);
    big_endian(bytes, 60, 4, frame_size);
    for (unsigned i = 0; i < 3; ++i) big_endian(bytes, header_size + i * 4, 4, i + 1);
    constexpr std::string_view data = "TRACK:1 TYPE:MODE2_RAW SUBTYPE:NONE FRAMES:5 PREGAP:0 PGTYPE:MODE2_RAW PGSUB:NONE POSTGAP:0";
    constexpr std::string_view audio = "TRACK:2 TYPE:AUDIO SUBTYPE:NONE FRAMES:3 PREGAP:1 PGTYPE:VAUDIO PGSUB:NONE POSTGAP:1";
    const auto second = metadata + 16 + static_cast<unsigned>(data.size()) + 1;
    const auto tag = [&](unsigned offset, std::string_view text, unsigned next) {
        string_at(bytes, offset, "CHT2");
        big_endian(bytes, offset + 4, 4, text.size() + 1);
        big_endian(bytes, offset + 8, 8, next);
        string_at(bytes, offset + 16, text);
    };
    tag(metadata, data, second);
    tag(second, audio, 0);
    for (unsigned frame = 0; frame < 12; ++frame) {
        bytes[hunk_size + frame * frame_size] = static_cast<std::uint8_t>(0x80 + frame);
        bytes[hunk_size + frame * frame_size + 15] = 2;
        for (unsigned i = 0; i < 8; ++i)
            bytes[hunk_size + frame * frame_size + 24 + i] = static_cast<std::uint8_t>(i + 1 + frame);
    }
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    output.close();
    check(static_cast<bool>(output), "could not write synthetic CHD");
}

void verify(const std::filesystem::path& path) {
    auto disc = rse::media::open_ps1_chd(path);
    const auto tracks = disc->tracks();
    check(tracks.size() == 2 && tracks[0].index1 == 0 && !tracks[0].audio
          && tracks[1].index0 == 5 && tracks[1].index1 == 6 && tracks[1].audio && disc->leadout() == 9,
          "CHD track, pregap, or leadout incorrect");
    rse::media::DiscSector sector;
    check(disc->read_sector(4, sector) && !sector.audio && sector.bytes[0] == 0x84,
          "CHD data hunk or track boundary incorrect");
    check(disc->read_sector(5, sector) && sector.audio && sector.bytes[0] == 0x88,
          "CHD stored pregap or four-frame track alignment incorrect");
    check(disc->read_sector(6, sector) && sector.audio && sector.bytes[0] == 0x89,
          "CHD index 1 read incorrect");
    check(disc->read_sector(8, sector) && sector.audio && sector.bytes[0] == 0,
          "CHD postgap read leaked a file byte");
    check(!disc->read_sector(9, sector) && sector.audio && sector.bytes[0] == 0,
          "CHD leadout read changed the caller's buffer");
}

void transfer_through_machine(const std::filesystem::path& path) {
    const auto load_constant = [](unsigned reg, unsigned value) { return 0x24000000u | (reg << 16) | value; };
    const auto store_byte = [](unsigned reg, unsigned port) { return 0xa1000000u | (reg << 16) | port; };
    const auto store_word = [](unsigned reg, unsigned port) { return 0xad000000u | (reg << 16) | port; };
    constexpr std::uint32_t read_interrupt = 0x91031803; // lbu r3, 0x1803(r8)
    constexpr std::uint32_t irq_type = 0x30630007;       // andi r3, r3, 7
    constexpr std::uint32_t wait_irq = 0x1060fffc;       // beq r3, r0, loop
    constexpr std::uint32_t nop = 0;
    const std::array program{
        0x3c08bf80u, load_constant(1, 1), store_byte(1, 0x1800),
        load_constant(2, 31), store_byte(2, 0x1802), store_byte(0, 0x1800),
        load_constant(3, 6), store_byte(3, 0x1801), store_byte(1, 0x1800),
        read_interrupt, nop, irq_type, wait_irq, nop, store_byte(2, 0x1803),
        read_interrupt, nop, irq_type, wait_irq, nop,
        store_byte(0, 0x1800), load_constant(3, 0x80), store_byte(3, 0x1803),
        load_constant(3, 0x100), store_word(3, 0x10b0), load_constant(3, 2), store_word(3, 0x10b4),
        0x3c030765u, 0x3463c321u, store_word(3, 0x10f0),
        0x3c030088u, store_word(3, 0x10f4), 0x3c031100u, store_word(3, 0x10b8),
        0x8d0410f4u, 0x8d051070u, nop, 0x1000ffffu, nop,
    };
    auto disc = rse::media::open_ps1_chd(path);
    std::vector<std::uint8_t> rom(rse::ps1::Machine::rom_size);
    unsigned position = 0;
    for (const auto instruction : program) {
        for (unsigned byte = 0; byte < 4; ++byte)
            rom[position++] = static_cast<std::uint8_t>(instruction >> (byte * 8));
    }
    rse::ps1::Machine board(rom, disc.get());
    board.advance_to(400'000);
    check(board.sectors_read() == 0 && board.ram()[0x100] == 0, "CD DMA arrived before the read interval");
    board.advance_to(510'000);
    constexpr std::array<std::uint8_t, 8> expected{1, 2, 3, 4, 5, 6, 7, 8};
    check(!board.faulted() && board.sectors_read() == 1
          && std::ranges::equal(board.ram().subspan(0x100, 8), expected), "CD DMA sector bytes incorrect");
    check(board.cpu_state().gpr[4] == 0x88880000 && board.cpu_state().gpr[5] == 0x0c,
          "CD data-ready or DMA completion IRQ missing");
}
}

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::invalid_argument("expected an output path for the authored CHD");
        make_fixture(argv[1]);
        verify(argv[1]);
        transfer_through_machine(argv[1]);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
