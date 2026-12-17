// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <filesystem>
#include <fstream>
#include <random>
#include <span>
#include <cstdint>
#include <stdexcept>
#include <utility>

namespace rse::media {
namespace fs = std::filesystem;
// Reserve a unique staging directory on the destination filesystem. A failed
// flush must never truncate the destination or remove another writer's file.
class StagingFile {
public:
    explicit StagingFile(const fs::path& parent) {
        std::random_device random;
        for (unsigned attempt = 0; attempt < 16; ++attempt) {
            auto directory = parent / (".rse-save-" + std::to_string(random()));
            auto file = directory / "flash";
            if (!fs::create_directory(directory)) continue;
            directory_ = std::move(directory);
            file_ = std::move(file);
            return;
        }
        throw std::runtime_error("Could not reserve a temporary save file");
    }
    StagingFile(const StagingFile&) = delete;
    StagingFile& operator=(const StagingFile&) = delete;
    ~StagingFile() {
        std::error_code ignored;
        fs::remove(file_, ignored);
        fs::remove(directory_, ignored);
    }
    const fs::path& path() const noexcept { return file_; }

private:
    fs::path directory_, file_;
};

inline void replace_save(const fs::path& path, std::span<const std::uint8_t> image) {
    StagingFile staging(path.parent_path());
    std::ofstream output(staging.path(), std::ios::binary);
    output.write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
    output.close();
    if (!output) throw std::runtime_error("Could not write and close the temporary save file");
    fs::rename(staging.path(), path);
}
}
