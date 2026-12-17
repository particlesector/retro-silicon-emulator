// SPDX-License-Identifier: Apache-2.0
#include <rse/media/ps1_card_file.hpp>
#include "atomic_save.hpp"

namespace rse::media {
Ps1CardFile::Ps1CardFile(std::filesystem::path path) : path_(std::filesystem::absolute(path)) {
    const auto status = std::filesystem::symlink_status(path_);
    if (!std::filesystem::exists(status)) return;
    if (!std::filesystem::is_regular_file(status)) throw std::runtime_error("PS1 card path must be a regular file");
    std::ifstream input(path_, std::ios::binary);
    std::array<std::uint8_t, devices::Ps1Card::size> bytes;
    if (!input.read(reinterpret_cast<char*>(bytes.data()), bytes.size()) || input.peek() != std::ifstream::traits_type::eof())
        throw std::runtime_error("PS1 card must contain exactly 131072 bytes");
    card_.load(bytes);
}

void Ps1CardFile::flush() {
    if (!card_.dirty()) return;
    replace_save(path_, card_.image());
    card_.mark_clean();
}
}
