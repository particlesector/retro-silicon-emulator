// SPDX-License-Identifier: Apache-2.0
#include <rse/media/ps1_chd.hpp>
#include <rse/media/ps1_card_file.hpp>
#include <rse/systems/ps1/machine.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using rse::Tick;
using rse::ps1::Machine;
using Path = std::filesystem::path;
using Arg = std::basic_string_view<Path::value_type>;

#ifdef _WIN32
#define RSE_PS1_ARG(value) L##value
#else
#define RSE_PS1_ARG(value) value
#endif

struct Capture { Tick tick{}; Path path; };
struct Pad { Tick press{}, release{}; std::uint16_t buttons{}; };
struct Options {
    Path firmware, disc, card, wav;
    Tick ticks{};
    std::vector<Capture> captures;
    std::vector<Pad> pads;
    bool trace{};
    bool analog{};
};

Tick number(Arg arg, int base = 10) {
    // Only ASCII digits are accepted in tick budgets and button masks.
    std::array<char, 24> digits{};
    if (arg.empty() || arg.size() >= digits.size()) throw std::invalid_argument("invalid number");
    for (std::size_t i = 0; i < arg.size(); ++i) {
        if (static_cast<unsigned>(arg[i]) > 127) throw std::invalid_argument("invalid number");
        digits[i] = static_cast<char>(arg[i]);
    }
    Tick value{};
    const auto* limit = digits.data() + arg.size();
    const auto [end, error] = std::from_chars(digits.data(), limit, value, base);
    if (error != std::errc{} || end != limit) throw std::invalid_argument("invalid number");
    return value;
}

Options parse(int argc, Path::value_type** argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const Arg flag = argv[index];
        const auto next = [&]() -> Arg {
            if (++index >= argc) throw std::invalid_argument("missing argument value");
            return argv[index];
        };
        if (flag == RSE_PS1_ARG("--bios")) options.firmware = next();
        else if (flag == RSE_PS1_ARG("--disc")) options.disc = next();
        else if (flag == RSE_PS1_ARG("--card")) options.card = next();
        else if (flag == RSE_PS1_ARG("--wav")) options.wav = next();
        else if (flag == RSE_PS1_ARG("--analog")) options.analog = true;
        else if (flag == RSE_PS1_ARG("--ticks")) options.ticks = number(next());
        else if (flag == RSE_PS1_ARG("--capture")) options.captures.push_back({number(next()), Path(next())});
        else if (flag == RSE_PS1_ARG("--pulse")) {
            const auto press = number(next());
            const auto release = number(next());
            const auto buttons = number(next(), 16);
            if (!buttons || buttons > 0xffff || press >= release) throw std::invalid_argument("invalid pad pulse");
            options.pads.push_back({press, release, static_cast<std::uint16_t>(buttons)});
        } else if (flag == RSE_PS1_ARG("--trace")) options.trace = true;
        else throw std::invalid_argument("unknown argument");
    }
    if (options.firmware.empty() || !options.ticks)
        throw std::invalid_argument("usage: rse-ps1 --bios ROM [--disc CHD] --ticks N "
                                    "[--capture TICK PPM]... [--pulse PRESS RELEASE HEX-MASK]... "
                                    "[--card PATH] [--wav PATH] [--analog] [--trace]");
    Tick prior = 0;
    for (const auto& capture : options.captures) {
        if (capture.tick < prior || capture.tick > options.ticks)
            throw std::invalid_argument("capture ticks must be ordered and within the run");
        prior = capture.tick;
    }
    prior = 0;
    for (const auto& pulse : options.pads) {
        if (pulse.press < prior || pulse.release > options.ticks)
            throw std::invalid_argument("pad pulses must be ordered, non-overlapping, and within the run");
        prior = pulse.release;
    }
    return options;
}

void save_capture(const Machine& machine, const Path& path) {
    const auto image = machine.gpu().scanout();
    if (image.rgb.empty()) {
        std::cout << "capture tick=" << machine.tick() << " display disabled\n";
        return;
    }
    std::ofstream out(path, std::ios::binary);
    out << "P6\n" << image.width << ' ' << image.height << "\n255\n";
    out.write(reinterpret_cast<const char*>(image.rgb.data()), static_cast<std::streamsize>(image.rgb.size()));
    out.close();
    if (!out) throw std::runtime_error("could not save frame capture");
    std::uint64_t digest = 0xcbf29ce484222325;
    for (auto byte : image.rgb) digest = (digest ^ byte) * 0x100000001b3;
    std::cout << "capture tick=" << machine.tick() << " display=" << image.width << 'x' << image.height
              << " sectors=" << machine.sectors_read() << " rgb-digest=" << std::hex << digest << std::dec << '\n';
}

void report_cpu(const Machine& machine, std::span<const std::uint8_t> firmware, std::uint32_t pc) {
    const auto& cpu = machine.cpu_state();
    std::cout << "tick=" << machine.tick() << std::hex << " pc=" << pc << " cause=" << cpu.cause
              << " epc=" << cpu.epc << " badv=" << cpu.bad_vaddr << " sr=" << cpu.status;
    const auto physical = pc & 0x1fffffff;
    if (physical < 0x00800000 || (physical >= 0x1fc00000 && physical < 0x1fc80000)) {
        const auto bytes = physical < 0x00800000 ? machine.ram() : firmware;
        const auto offset = physical & (bytes.size() - 4);
        std::uint32_t instruction{};
        for (unsigned i = 0; i < 4; ++i) instruction |= std::uint32_t{bytes[offset + i]} << (8 * i);
        std::cout << " word=" << instruction;
    }
    for (unsigned i = 0; i < cpu.gpr.size(); ++i)
        std::cout << " r" << i << '=' << cpu.gpr[i];
    std::cout << std::dec << '\n';
}

void advance(Machine& machine, Tick target, bool trace, std::span<const std::uint8_t> firmware) {
    if (!trace) {
        machine.advance_to(target);
        return;
    }
    while (machine.tick() < target && !machine.faulted()) {
        const auto epc = machine.cpu_state().epc;
        machine.advance_to(machine.tick() + 1);
        const auto& cpu = machine.cpu_state();
        const auto code = (cpu.cause >> 2) & 31;
        if (cpu.epc != epc && code != 0 && code != 8) {
            report_cpu(machine, firmware, cpu.epc + ((cpu.cause >> 31) ? 4 : 0));
            throw std::runtime_error("unexpected CPU exception during traced execution");
        }
    }
}

std::uint32_t le_word(std::span<const std::uint8_t> bytes, unsigned offset) {
    std::uint32_t word = 0;
    for (unsigned i = 0; i < 4; ++i) word |= std::uint32_t{bytes[offset + i]} << (i * 8);
    return word;
}

std::span<const std::uint8_t> user_data(const rse::media::DiscSector& sector) {
    if (sector.audio) return {};
    if (sector.bytes[15] == 1) return std::span{sector.bytes}.subspan(16, 2048);
    if (sector.bytes[15] == 2 && !(sector.bytes[18] & 0x20))
        return std::span{sector.bytes}.subspan(24, 2048);
    return {};
}

std::string boot_path(rse::media::Ps1Disc& disc) {
    rse::media::DiscSector sector;
    if (!disc.read_sector(16, sector)) return {};
    const auto descriptor = user_data(sector);
    if (descriptor.empty() || descriptor[0] != 1
        || std::string_view(reinterpret_cast<const char*>(descriptor.data() + 1), 5) != "CD001"
        || descriptor[156] < 34) return {};
    const auto first = le_word(descriptor, 158);
    const auto size = le_word(descriptor, 166);
    const auto blocks = (std::uint64_t{size} + 2047) / 2048;
    if (first >= disc.leadout() || blocks > disc.leadout() - first || blocks > 64) return {};
    for (unsigned block = 0; block < blocks; ++block) {
        if (!disc.read_sector(first + block, sector)) return {};
        const auto directory = user_data(sector);
        for (unsigned offset = 0; offset < directory.size();) {
            const auto length = directory[offset];
            if (!length) break;
            if (length < 34 || length > directory.size() - offset) return {};
            const auto entry = directory.subspan(offset, length);
            const auto name_length = entry[32];
            if (name_length > entry.size() - 33) return {};
            const std::string_view name{reinterpret_cast<const char*>(entry.data() + 33), name_length};
            if (name == "SYSTEM.CNF;1" && !(entry[25] & 2)) {
                const auto config_lba = le_word(entry, 2);
                const auto config_size = le_word(entry, 10);
                if (!config_size || config_size > 2048 || !disc.read_sector(config_lba, sector)) return {};
                const auto data = user_data(sector);
                if (data.empty()) return {};
                const std::string_view text{reinterpret_cast<const char*>(data.data()), config_size};
                const auto start = text.find("cdrom:");
                if (start == text.npos) return {};
                const auto path = text.substr(start);
                const auto end = path.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.;:\\");
                return std::string(path.substr(0, end));
            }
            offset += length;
        }
    }
    return {};
}

void print_disc(rse::media::Ps1Disc& disc) {
    constexpr std::array names{"unknown", "Japan", "North America", "Europe"};
    std::cout << "disc region=" << names[static_cast<unsigned>(disc.region())]
              << " leadout=" << disc.leadout() << '\n';
    for (const auto& track : disc.tracks())
        std::cout << "track=" << track.number << " index0=" << track.index0
                  << " index1=" << track.index1 << (track.audio ? " audio\n" : " data\n");
    const auto boot = boot_path(disc);
    if (!boot.empty()) std::cout << "boot=" << boot << '\n';
}

class Wav {
public:
    Wav(const Path& path, Tick ticks) {
        const auto samples = ticks / 768;
        if (samples > (0xffffffffu - 36) / 4) throw std::invalid_argument("WAV budget exceeds RIFF capacity");
        out_.open(path, std::ios::binary);
        if (!out_) throw std::runtime_error("cannot open WAV capture");
        out_.write("RIFF", 4);
        write(36 + static_cast<unsigned>(samples) * 4, 4);
        out_.write("WAVEfmt ", 8);
        write(16, 4);
        write(1, 2);
        write(2, 2);
        write(44100, 4);
        write(44100 * 4, 4);
        write(4, 2);
        write(16, 2);
        out_.write("data", 4);
        write(static_cast<unsigned>(samples) * 4, 4);
    }
    void sample(rse::audio::Ps1SpuPort::Stereo stereo) {
        for (auto channel : stereo) write(static_cast<std::uint16_t>(channel), 2);
    }
    void finish() {
        out_.close();
        if (!out_) throw std::runtime_error("could not save WAV capture");
    }
private:
    void write(unsigned value, unsigned bytes) {
        for (unsigned i = 0; i < bytes; ++i) out_.put(static_cast<char>(value >> (8 * i)));
    }
    std::ofstream out_;
};

int run(const Options& options) {
    std::vector<std::uint8_t> firmware(Machine::rom_size);
    std::ifstream rom(options.firmware, std::ios::binary);
    if (!rom.read(reinterpret_cast<char*>(firmware.data()), static_cast<std::streamsize>(firmware.size()))
        || rom.peek() != std::ifstream::traits_type::eof())
        throw std::runtime_error("expected a 512 KiB PS1 BIOS image");
    auto disc = options.disc.empty() ? nullptr : rse::media::open_ps1_chd(options.disc);
    if (disc) print_disc(*disc);
    Machine machine(firmware, disc.get());
    std::optional<rse::media::Ps1CardFile> card;
    if (!options.card.empty()) {
        card.emplace(options.card);
        machine.attach_card(&card->card());
    }
    if (options.analog) machine.set_pad_axes(std::array<std::uint8_t, 4>{128, 128, 128, 128});
    std::optional<Wav> wav;
    if (!options.wav.empty()) {
        wav.emplace(options.wav, options.ticks);
        machine.set_audio_sink([&](Tick, auto stereo) { wav->sample(stereo); });
    }
    std::size_t capture = 0, pulse = 0;
    bool pressed = false;
    do {
        auto target = options.ticks;
        if (capture < options.captures.size()) target = std::min(target, options.captures[capture].tick);
        if (pulse < options.pads.size())
            target = std::min(target, pressed ? options.pads[pulse].release : options.pads[pulse].press);
        advance(machine, target, options.trace, firmware);
        if (machine.faulted()) {
            report_cpu(machine, firmware, machine.cpu_state().pc);
            throw std::runtime_error("PS1 execution stopped on an unsupported instruction");
        }
        while (capture < options.captures.size() && options.captures[capture].tick == target)
            save_capture(machine, options.captures[capture++].path);
        if (pulse < options.pads.size() && pressed && options.pads[pulse].release == target) {
            machine.set_pad_buttons(0);
            ++pulse;
            pressed = false;
        }
        if (pulse < options.pads.size() && !pressed && options.pads[pulse].press == target) {
            machine.set_pad_buttons(options.pads[pulse].buttons);
            pressed = true;
        }
    } while (machine.tick() < options.ticks);
    if (card) card->flush();
    if (wav) wav->finish();
    std::cout << "tick=" << machine.tick() << " frames=" << machine.gpu().frames()
              << " sectors=" << machine.sectors_read() << " pc=" << std::hex << machine.cpu_state().pc
              << " irq=" << machine.interrupt_status() << '\n';
    return 0;
}
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    try {
        if (argc == 3 && Arg(argv[1]) == RSE_PS1_ARG("--inspect")) {
            print_disc(*rse::media::open_ps1_chd(argv[2]));
            return 0;
        }
        return run(parse(argc, argv));
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
