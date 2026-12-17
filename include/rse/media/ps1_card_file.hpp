// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <rse/devices/ps1_card.hpp>
#include <filesystem>

namespace rse::media {
// Host-owned raw memory card. Flush explicitly at the host persistence boundary.
class Ps1CardFile {
public:
    explicit Ps1CardFile(std::filesystem::path path);
    void flush();
    [[nodiscard]] devices::Ps1Card& card() { return card_; }
private:
    std::filesystem::path path_;
    devices::Ps1Card card_;
};
}
