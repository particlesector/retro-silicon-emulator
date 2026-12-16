// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace rse::media {

inline constexpr unsigned cd_sector_bytes = 2352;
inline constexpr unsigned cd_frames_per_second = 75;
inline constexpr unsigned cd_leadin_frames = 150;
inline constexpr unsigned cd_last_lba = 99 * 60 * 75 + 59 * 75 + 74 - cd_leadin_frames;

enum class DiscRegion { unknown, japan, north_america, europe };

struct DiscTrack {
    unsigned number{};
    unsigned index0{};
    unsigned index1{};
    bool audio{};
};

struct DiscSector {
    std::array<std::uint8_t, cd_sector_bytes> bytes{};
    bool audio{};
};

// LBA zero is the first track's index 1 (absolute MSF 00:02:00).
// A failed read leaves output unchanged. Use one image on one emulation thread.
class Ps1Disc {
public:
    virtual ~Ps1Disc() = default;
    [[nodiscard]] virtual std::span<const DiscTrack> tracks() const = 0;
    [[nodiscard]] virtual unsigned leadout() const = 0;
    [[nodiscard]] virtual DiscRegion region() const = 0;
    virtual bool read_sector(unsigned lba, DiscSector& output) = 0;
};

} // namespace rse::media
