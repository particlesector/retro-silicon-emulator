// SPDX-License-Identifier: Apache-2.0
#include <rse/media/ps1_chd.hpp>

#include <libchdr/chd.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace rse::media {
namespace {
constexpr unsigned chd_frame_bytes = 2448;
constexpr unsigned track_alignment = 4;
constexpr unsigned max_hunk_bytes = chd_frame_bytes * 64;

enum class Layout { raw, mode1, mode2, form1, form2, audio };

struct TrackStorage {
    Layout layout{};
    Layout pregap_layout{};
    unsigned first_file_frame{};
    unsigned stored_frames{};
    unsigned virtual_pregap{};
};

std::optional<Layout> layout_from_name(std::string_view name) {
    if (name == "MODE1_RAW" || name == "MODE2_RAW") return Layout::raw;
    if (name == "MODE1") return Layout::mode1;
    if (name == "MODE2" || name == "MODE2_FORM_MIX") return Layout::mode2;
    if (name == "MODE2_FORM1") return Layout::form1;
    if (name == "MODE2_FORM2") return Layout::form2;
    if (name == "AUDIO") return Layout::audio;
    return {};
}

std::string_view field(std::string_view metadata, std::string_view key) {
    while (!metadata.empty()) {
        const auto end = metadata.find(' ');
        const auto token = metadata.substr(0, end);
        if (token.starts_with(key)) return token.substr(key.size());
        if (end == metadata.npos) break;
        metadata.remove_prefix(end + 1);
    }
    return {};
}

unsigned number(std::string_view token) {
    if (token.empty()) throw std::runtime_error("missing CHD track field");
    unsigned value{};
    const auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), value);
    if (error != std::errc{} || end != token.data() + token.size() || value > cd_last_lba)
        throw std::runtime_error("invalid CHD track size or number");
    return value;
}

std::uint8_t bcd(unsigned value) {
    return static_cast<std::uint8_t>((value / 10) * 16 + (value % 10));
}

void normalize(DiscSector& target, Layout layout, unsigned lba, const std::uint8_t* source) {
    std::span out{target.bytes};
    target.audio = layout == Layout::audio;
    if (layout == Layout::audio || layout == Layout::raw) {
        if (source) std::copy_n(source, out.size(), out.begin());
        return;
    }
    std::fill_n(out.begin() + 1, 10, std::uint8_t{0xff});
    const auto absolute = lba + cd_leadin_frames;
    out[12] = bcd(absolute / 4500);
    out[13] = bcd((absolute / 75) % 60);
    out[14] = bcd(absolute % 75);
    out[15] = layout == Layout::mode1 ? 1 : 2;
    if (layout == Layout::form2) out[18] = out[22] = 0x20;
    if (!source) return;
    switch (layout) {
    case Layout::mode1: std::copy_n(source, 2048, out.begin() + 16); break;
    case Layout::mode2: std::copy_n(source, 2336, out.begin() + 16); break;
    case Layout::form1: std::copy_n(source, 2048, out.begin() + 24); break;
    case Layout::form2: std::copy_n(source, 2324, out.begin() + 24); break;
    default: break;
    }
}

struct FileClose { void operator()(std::FILE* file) const { std::fclose(file); } };
struct ChdClose { void operator()(chd_file* file) const { chd_close(file); } };

class ChdDisc final : public Ps1Disc {
public:
    explicit ChdDisc(const std::filesystem::path& path);
    std::span<const DiscTrack> tracks() const override { return tracks_; }
    unsigned leadout() const override { return leadout_; }
    DiscRegion region() const override { return region_; }
    bool read_sector(unsigned lba, DiscSector& output) override;

private:
    void read_tracks(const chd_header& header);
    DiscRegion identify_region();

    // The CHD handle must close before the borrowed stdio handle.
    std::unique_ptr<std::FILE, FileClose> file_;
    std::unique_ptr<chd_file, ChdClose> chd_;
    std::vector<DiscTrack> tracks_;
    std::vector<TrackStorage> storage_;
    std::vector<std::uint8_t> hunk_;
    std::uint32_t current_hunk_ = std::numeric_limits<std::uint32_t>::max();
    unsigned leadout_{};
    DiscRegion region_{};
};

ChdDisc::ChdDisc(const std::filesystem::path& path) {
    std::FILE* file = nullptr;
#ifdef _WIN32
    if (_wfopen_s(&file, path.c_str(), L"rb") != 0) file = nullptr;
#else
    file = std::fopen(path.c_str(), "rb");
#endif
    if (!file) throw std::runtime_error("cannot open CHD image");
    file_.reset(file);
    chd_file* handle = nullptr;
    const auto error = chd_open_file(file, CHD_OPEN_READ, nullptr, &handle);
    if (error != CHDERR_NONE) throw std::runtime_error(chd_error_string(error));
    chd_.reset(handle);
    const auto& header = *chd_get_header(handle);
    if (header.unitbytes != chd_frame_bytes || !header.hunkbytes
        || header.hunkbytes % chd_frame_bytes || header.hunkbytes > max_hunk_bytes
        || header.logicalbytes % chd_frame_bytes)
        throw std::runtime_error("CHD does not contain compatible CD sectors");
    read_tracks(header);
    hunk_.resize(header.hunkbytes);
    region_ = identify_region();
}

void ChdDisc::read_tracks(const chd_header& header) {
    unsigned file_frame = 0;
    for (unsigned index = 0; index <= 99; ++index) {
        std::array<char, 256> text{};
        std::uint32_t length{};
        const auto capacity = static_cast<std::uint32_t>(text.size());
        auto error = chd_get_metadata(chd_.get(), CDROM_TRACK_METADATA2_TAG, index,
                                      text.data(), capacity, &length, nullptr, nullptr);
        const bool extended = error == CHDERR_NONE;
        if (error == CHDERR_METADATA_NOT_FOUND) {
            error = chd_get_metadata(chd_.get(), CDROM_TRACK_METADATA_TAG, index,
                                     text.data(), capacity, &length, nullptr, nullptr);
        }
        if (error == CHDERR_METADATA_NOT_FOUND) break;
        if (error != CHDERR_NONE || length == 0 || length >= text.size() || index == 99)
            throw std::runtime_error("invalid CHD CD track metadata");
        const std::string_view entry{text.data()};
        const auto format = layout_from_name(field(entry, "TYPE:"));
        const auto track = number(field(entry, "TRACK:"));
        const auto frames = number(field(entry, "FRAMES:"));
        const auto pregap = extended ? number(field(entry, "PREGAP:")) : 0;
        const auto postgap = extended ? number(field(entry, "POSTGAP:")) : 0;
        const auto pgtype = field(entry, "PGTYPE:");
        const bool stored_pregap = pregap && pgtype.starts_with('V');
        const auto pg_layout = stored_pregap ? layout_from_name(pgtype.substr(1)) : format;
        if (!format || !pg_layout || track != index + 1 || frames == 0 || (stored_pregap && pregap >= frames))
            throw std::runtime_error("unsupported CHD CD track layout");
        const auto index0 = leadout_;
        const auto virtual_pregap = stored_pregap ? 0 : (index == 0 ? 0 : pregap);
        const auto first_pregap = index == 0 && stored_pregap ? pregap : 0;
        const auto index1 = index0 + (stored_pregap ? pregap - first_pregap : virtual_pregap);
        const auto length_on_disc = frames - first_pregap + virtual_pregap + postgap;
        leadout_ += length_on_disc;
        if (leadout_ > cd_last_lba || std::uint64_t{file_frame + frames} > header.logicalbytes / chd_frame_bytes)
            throw std::runtime_error("CHD track exceeds image or CD address range");
        tracks_.push_back({track, index0, index1, *format == Layout::audio});
        storage_.push_back({*format, *pg_layout, file_frame + first_pregap, frames - first_pregap, virtual_pregap});
        file_frame += (frames + track_alignment - 1) & ~(track_alignment - 1);
    }
    if (tracks_.empty()) throw std::runtime_error("CHD is missing CD track metadata");
}

bool ChdDisc::read_sector(unsigned lba, DiscSector& output) {
    if (lba >= leadout_) return false;
    const auto track = std::upper_bound(tracks_.begin(), tracks_.end(), lba,
        [](unsigned frame, const DiscTrack& entry) { return frame < entry.index0; }) - tracks_.begin() - 1;
    const auto& map = storage_[track];
    const auto relative = lba - tracks_[track].index0;
    const auto layout = lba < tracks_[track].index1 ? map.pregap_layout : map.layout;
    DiscSector sector;
    if (relative < map.virtual_pregap || relative - map.virtual_pregap >= map.stored_frames) {
        normalize(sector, layout, lba, nullptr);
    } else {
        const auto frame = map.first_file_frame + relative - map.virtual_pregap;
        const auto frames_per_hunk = static_cast<unsigned>(hunk_.size() / chd_frame_bytes);
        const auto hunk = frame / frames_per_hunk;
        if (current_hunk_ != hunk) {
            current_hunk_ = std::numeric_limits<std::uint32_t>::max();
            if (chd_read(chd_.get(), hunk, hunk_.data()) != CHDERR_NONE) return false;
            current_hunk_ = hunk;
        }
        normalize(sector, layout, lba, hunk_.data() + (frame % frames_per_hunk) * chd_frame_bytes);
    }
    output = sector;
    return true;
}

DiscRegion ChdDisc::identify_region() {
    DiscSector sector;
    if (!read_sector(4, sector) || sector.audio) return DiscRegion::unknown;
    // The regional imprint wraps in the middle of "America" or "Europe".
    const std::string_view bytes{reinterpret_cast<const char*>(sector.bytes.data()), sector.bytes.size()};
    if (bytes.find("Licensed") == bytes.npos) return DiscRegion::unknown;
    if (bytes.find("Sony Computer Entertainment Amer") != bytes.npos) return DiscRegion::north_america;
    if (bytes.find("Sony Computer Entertainment Euro") != bytes.npos) return DiscRegion::europe;
    if (bytes.find("Sony Computer Entertainment Inc.") != bytes.npos) return DiscRegion::japan;
    return DiscRegion::unknown;
}
}

std::unique_ptr<Ps1Disc> open_ps1_chd(const std::filesystem::path& path) {
    return std::make_unique<ChdDisc>(path);
}

} // namespace rse::media
