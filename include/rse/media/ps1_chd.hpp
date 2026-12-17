// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <rse/media/ps1_disc.hpp>

#include <filesystem>
#include <memory>

namespace rse::media {

// Opens a standalone CD CHD. Throws std::runtime_error on invalid or unsupported media.
[[nodiscard]] std::unique_ptr<Ps1Disc> open_ps1_chd(const std::filesystem::path& path);

} // namespace rse::media
