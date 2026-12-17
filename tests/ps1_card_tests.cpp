// SPDX-License-Identifier: Apache-2.0
#include <rse/devices/ps1_sio0.hpp>
#include <rse/media/ps1_card_file.hpp>
#include <iostream>
#include <stdexcept>
#include <string_view>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace {
using rse::devices::Ps1Card;
using rse::devices::Ps1Sio0;
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }

struct Bus {
    Ps1Sio0 sio;
    explicit Bus(Ps1Card* card = nullptr) {
        sio.attach_card(card);
        sio.write_mode(13);
        sio.write_reload(2);
    }
    void select() {
        sio.write_control(0);
        sio.write_control(3);
    }
    std::uint8_t send(std::uint8_t byte) {
        sio.write_data(byte);
        for (unsigned tick = 0; tick < 600; ++tick) sio.clock();
        check((sio.status() & 2) != 0, "SIO reply missing");
        return static_cast<std::uint8_t>(sio.read_data());
    }
};

void pad() {
    Bus bus;
    bus.sio.set_analog(std::array<std::uint8_t, 4>{1, 2, 3, 4});
    bus.sio.set_buttons(0x4080);
    bus.select();
    check(bus.send(1) == 0xff && bus.send(0x42) == 0x73 && bus.send(0) == 0x5a, "DualShock ID");
    check(bus.send(0) == 0x7f && bus.send(0) == 0xbf, "DualShock buttons");
    for (unsigned axis = 1; axis <= 4; ++axis) check(bus.send(0) == axis, "DualShock axis order");
    bus.select();
    bus.send(1); bus.send(0x43); bus.send(0); bus.send(1);
    for (int i = 0; i < 5; ++i) bus.send(0);
    bus.select();
    bus.send(1);
    check(bus.send(0x44) == 0xf3, "DualShock config ID");
    bus.send(0);
    for (int i = 0; i < 6; ++i) bus.send(0);
    bus.select();
    bus.send(1); bus.send(0x43); bus.send(0); bus.send(0);
    for (int i = 0; i < 5; ++i) bus.send(0);
    bus.select();
    bus.send(1);
    check(bus.send(0x42) == 0x41, "DualShock digital mode");
}

void address(Bus& bus, std::uint8_t command) {
    bus.select();
    check(bus.send(0x81) == 0xff, "card select");
    bus.send(command);
    check(bus.send(0) == 0x5a && bus.send(0) == 0x5d, "card IDs");
    bus.send(0);
    bus.send(64);
}

void write(Ps1Card& card, unsigned seed, bool good) {
    Bus bus(&card);
    address(bus, 'W');
    unsigned checksum = 64;
    for (unsigned i = 0; i < 128; ++i) {
        const auto byte = static_cast<std::uint8_t>(seed + i);
        checksum ^= byte;
        bus.send(byte);
    }
    bus.send(static_cast<std::uint8_t>(checksum ^ unsigned(!good)));
    check(bus.send(0) == 0x5c && bus.send(0) == 0x5d && bus.send(0) == (good ? 0x47 : 0x4e),
          "card write checksum or completion status");
}

void read(Ps1Card& card, unsigned seed) {
    Bus bus(&card);
    address(bus, 'R');
    check(bus.send(0) == 0x5c && bus.send(0) == 0x5d && bus.send(0) == 0 && bus.send(0) == 64,
          "card read header");
    unsigned checksum = 64;
    for (unsigned i = 0; i < 128; ++i) {
        const auto value = bus.send(0);
        check(value == static_cast<std::uint8_t>(seed + i), "card sector data");
        checksum ^= value;
    }
    check(bus.send(0) == checksum && bus.send(0) == 0x47, "card read checksum");
}
}

int main(int argc, char** argv) {
    try {
        if (argc != 3) throw std::invalid_argument("expected phase and fixture path");
        rse::media::Ps1CardFile file(argv[2]);
        if (std::string_view(argv[1]) == "write") {
            pad();
            write(file.card(), 81, true);
            file.flush();
            write(file.card(), 32, true);
            file.flush();
            write(file.card(), 81, false);
            check(!file.card().dirty(), "bad checksum marked the card dirty");
            read(file.card(), 32);
        } else {
            read(file.card(), 32);
#ifdef _WIN32
            const auto handle = CreateFileW(std::filesystem::path(argv[2]).c_str(), GENERIC_READ,
                                            FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            check(handle != INVALID_HANDLE_VALUE, "could not lock existing card against replacement");
            bool failed = false;
            try {
                write(file.card(), 98, true);
                file.flush();
            } catch (const std::filesystem::filesystem_error&) {
                failed = true;
            } catch (...) {
                CloseHandle(handle);
                throw;
            }
            CloseHandle(handle);
            check(failed && file.card().dirty(), "failed replacement lost retry state");
            rse::media::Ps1CardFile reopened(argv[2]);
            read(reopened.card(), 32);
            file.flush();
            check(!file.card().dirty(), "successful retry left the card dirty");
            rse::media::Ps1CardFile retried(argv[2]);
            read(retried.card(), 98);
#endif
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
