// SPDX-License-Identifier: Apache-2.0
#include "gba_save.hpp"
#include "../media/atomic_save.hpp"

namespace rse::session {
namespace fs = std::filesystem;

FileBackedGba::FileBackedGba(std::span<const std::uint8_t> bios, std::span<const std::uint8_t> rom,
                             const fs::path& cartridge)
    : gba::Session(bios, rom) {
    if (!flash()) return;
    save_ = fs::canonical(cartridge);
    save_ += ".sav";
    const auto status = fs::symlink_status(save_);
    if (!fs::exists(status)) return;
    if (!fs::is_regular_file(status)) throw std::runtime_error("GBA save is not a regular file: " + save_.string());
    std::ifstream input(save_, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("Cannot open GBA save: " + save_.string());
    std::array<std::uint8_t, cartridge::Flash1M::image_size> image;
    if (input.tellg() != static_cast<std::streamoff>(image.size()))
        throw std::runtime_error("GBA save must be exactly 131072 bytes: " + save_.string());
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(image.data()), static_cast<std::streamsize>(image.size())))
        throw std::runtime_error("Cannot read complete GBA save: " + save_.string());
    flash()->load_image(image);
}

void FileBackedGba::flush_save() {
    if (!flash() || !flash()->dirty()) return;
    try {
        media::replace_save(save_, flash()->image());
    } catch (const std::exception& error) {
        throw std::runtime_error("Cannot flush GBA save " + save_.string() + ": " + error.what());
    }
    flash()->mark_clean();
}

}
