// SPDX-License-Identifier: Apache-2.0
#include <rse/devices/ps1_cdrom.hpp>

#include <algorithm>
#include <optional>

namespace rse::devices {
namespace {
constexpr unsigned single_speed_cycles = 33'868'800 / 75;
constexpr unsigned command_ack_cycles = 25'000;
constexpr std::uint8_t ready_irq = 1;
constexpr std::uint8_t complete_irq = 2;
constexpr std::uint8_t acknowledge_irq = 3;
constexpr std::uint8_t end_irq = 4;
constexpr std::uint8_t error_irq = 5;
constexpr int xa_filter[29][7]{
#include "ps1_xa_filter.inc"
};
std::int16_t clip(int v) { return static_cast<std::int16_t>(std::clamp(v, -32768, 32767)); }

std::optional<unsigned> from_bcd(unsigned value) {
    if ((value & 15) > 9 || (value >> 4) > 9) return {};
    return (value >> 4) * 10 + (value & 15);
}

std::uint8_t bcd(unsigned value) {
    return static_cast<std::uint8_t>(((value / 10) << 4) | (value % 10));
}

std::array<std::uint8_t, 3> to_msf(unsigned frame) {
    return {bcd(frame / 4500), bcd((frame / 75) % 60), bcd(frame % 75)};
}
}

Ps1Cdrom::Ps1Cdrom(media::Ps1Disc* disc) : disc_(disc), motor_(disc != nullptr) {}

void Ps1Cdrom::reset() {
    *this = Ps1Cdrom(disc_);
}

std::uint8_t Ps1Cdrom::read(unsigned port) {
    switch (port) {
    case 0:
        return static_cast<std::uint8_t>(index_ | (!parameter_count_ ? 8 : 0)
            | (parameter_count_ < parameters_.size() ? 16 : 0)
            | (response_index_ < response_size_ ? 32 : 0) | (dma_request() ? 64 : 0)
            | (command_pending_ ? 128 : 0));
    case 1:
        if (!response_size_) return 0;
        {
            const auto value = response_[response_index_ % response_.size()];
            response_index_ = (response_index_ + 1) % static_cast<unsigned>(response_.size());
            return value;
        }
    case 2: return read_data();
    case 3: return static_cast<std::uint8_t>(0xe0 | ((index_ & 1) ? interrupt_flags_ : interrupt_enable_));
    default: return 0;
    }
}

void Ps1Cdrom::write(unsigned port, std::uint8_t value) {
    if (port == 0) {
        index_ = value & 3;
    } else if (port == 1 && index_ == 0) {
        command_ = value;
        command_pending_ = true;
        command_cycles_ = command_ == 0x0a ? 80'000 : command_ack_cycles;
    } else if (port == 2 && index_ == 0) {
        if (parameter_count_ < parameters_.size()) parameters_[parameter_count_++] = value;
    } else if (port == 2 && index_ == 1) {
        interrupt_enable_ = value & 31;
    } else if (port == 3 && index_ == 0) {
        request_data((value & 0x80) != 0);
    } else if (port == 3 && index_ == 1) {
        if (value & 0x80) {
            reset();
            return;
        }
        const auto previous = interrupt_flags_;
        interrupt_flags_ &= ~(value & 31u);
        if (previous && !interrupt_flags_) {
            irq_recovery_ = 1;
            response_index_ = response_size_;
        }
        if (value & 0x40) parameter_count_ = 0;
    } else if (index_ == 2 && (port == 2 || port == 3)) {
        pending_volume_[port - 2] = value;
    } else if (index_ == 3 && (port == 1 || port == 2)) {
        pending_volume_[port + 1] = value;
    } else if (index_ == 3 && port == 3) {
        xa_muted_ = (value & 1) != 0;
        if (value & 0x20) volume_ = pending_volume_;
    }
}

void Ps1Cdrom::clock() {
    if (command_cycles_) --command_cycles_;
    if (operation_cycles_) --operation_cycles_;
    if (sector_cycles_) --sector_cycles_;
    if (irq_recovery_) {
        --irq_recovery_;
        return;
    }
    if (interrupt_flags_) return;
    if (command_pending_ && !command_cycles_) complete_command();
    else if (next_response_ && !operation_cycles_) complete_operation();
    else if (!sector_cycles_ && (activity_ == Activity::reading || activity_ == Activity::playing)) clock_sector();
}

void Ps1Cdrom::respond(unsigned interrupt, std::initializer_list<std::uint8_t> response) {
    response_index_ = 0;
    response_size_ = static_cast<unsigned>(response.size());
    response_.fill(0);
    std::ranges::copy(response, response_.begin());
    interrupt_flags_ = interrupt;
}

std::uint8_t Ps1Cdrom::drive_status() const {
    const auto state = activity_ == Activity::reading ? 0x20
        : activity_ == Activity::seeking ? 0x40 : activity_ == Activity::playing ? 0x80 : 0;
    return static_cast<std::uint8_t>(state | (motor_ ? 2 : 0));
}

unsigned Ps1Cdrom::sector_period() const {
    return single_speed_cycles / ((mode_ & 0x80) && activity_ != Activity::playing ? 2 : 1);
}

unsigned Ps1Cdrom::seek_delay() const {
    const auto distance = position_ > location_ ? position_ - location_ : location_ - position_;
    return 120'000 + std::min(4'000'000u, distance * 12);
}

const media::DiscTrack* Ps1Cdrom::track_at(unsigned lba) const {
    if (!disc_ || lba >= disc_->leadout()) return nullptr;
    const auto tracks = disc_->tracks();
    const auto next = std::ranges::upper_bound(tracks, lba, {}, &media::DiscTrack::index0);
    return next != tracks.begin() ? &*(next - 1) : nullptr;
}

void Ps1Cdrom::complete_command() {
    const auto stat = drive_status();
    const auto error = [&](std::uint8_t reason) {
        respond(error_irq, {static_cast<std::uint8_t>(stat | 1), reason});
    };
    const auto expect = [&](unsigned count) {
        if (parameter_count_ == count) return true;
        error(0x20);
        return false;
    };
    const auto begin_operation = [&](unsigned cycles) {
        next_response_ = command_;
        operation_cycles_ = cycles;
        respond(acknowledge_irq, {stat});
    };
    const auto begin_stream = [&](Activity activity) {
        if (!disc_) { error(0x80); return; }
        if (location_pending_ || activity_ != activity) reset_audio_stream();
        if (location_pending_) {
            sector_cycles_ = seek_delay();
            position_ = location_;
        } else if (activity_ != activity) {
            sector_cycles_ = sector_period();
        }
        location_pending_ = false;
        motor_ = true;
        activity_ = activity;
        next_response_ = 0;
        respond(acknowledge_irq, {stat});
    };

    switch (command_) {
    case 0x0b: case 0x0c:
        if (expect(0)) {
            muted_ = command_ == 0x0b;
            respond(acknowledge_irq, {stat});
        }
        break;
    case 0x01:
        if (expect(0)) respond(acknowledge_irq, {stat});
        break;
    case 0x02: {
        if (!expect(3)) break;
        const auto minutes = from_bcd(parameters_[0]), seconds = from_bcd(parameters_[1]);
        const auto frames = from_bcd(parameters_[2]);
        if (!minutes || !seconds || !frames || *seconds >= 60 || *frames >= 75) {
            error(0x10);
            break;
        }
        const auto absolute = *minutes * 4500 + *seconds * 75 + *frames;
        if (absolute < media::cd_leadin_frames) { error(0x10); break; }
        location_ = absolute - media::cd_leadin_frames;
        location_pending_ = true;
        respond(acknowledge_irq, {stat});
        break;
    }
    case 0x03:
        if (parameter_count_ > 1) { error(0x20); break; }
        if (disc_ && parameter_count_ == 1 && parameters_[0]) {
            const auto track = from_bcd(parameters_[0]);
            if (!track || !*track || *track > disc_->tracks().size()) { error(0x10); break; }
            location_ = disc_->tracks()[*track - 1].index1;
            location_pending_ = true;
        }
        begin_stream(Activity::playing);
        break;
    case 0x06: case 0x1b:
        if (expect(0)) begin_stream(Activity::reading);
        break;
    case 0x07:
        if (!expect(0)) break;
        if (!disc_) error(0x80);
        else begin_operation(100'000);
        break;
    case 0x08: case 0x09: case 0x0a: case 0x1c:
        if (!expect(0)) break;
        activity_ = Activity::stopped;
        sector_cycles_ = 0;
        reset_audio_stream();
        if (command_ == 0x0a || command_ == 0x1c) {
            mode_ = command_ == 0x0a ? 0x20 : 0;
            location_pending_ = sector_valid_ = false;
            request_data(false);
            location_ = position_ = last_position_ = 0;
        }
        if (command_ == 0x1c) {
            next_response_ = 0;
            respond(acknowledge_irq, {stat});
        } else begin_operation(command_ == 0x09 && disc_ ? 2 * sector_period() : 100'000);
        break;
    case 0x0d:
        if (expect(2)) {
            filter_file_ = parameters_[0];
            filter_channel_ = parameters_[1];
            respond(acknowledge_irq, {stat});
        }
        break;
    case 0x0e:
        if (expect(1)) {
            mode_ = parameters_[0];
            respond(acknowledge_irq, {stat});
        }
        break;
    case 0x0f:
        if (expect(0)) respond(acknowledge_irq, {stat, static_cast<std::uint8_t>(mode_), 0,
            static_cast<std::uint8_t>(filter_file_), static_cast<std::uint8_t>(filter_channel_)});
        break;
    case 0x10:
        if (!expect(0)) break;
        if (!sector_valid_ || sector_.audio) { error(0x80); break; }
        respond(acknowledge_irq, {sector_.bytes[12], sector_.bytes[13], sector_.bytes[14], sector_.bytes[15],
                                 sector_.bytes[16], sector_.bytes[17], sector_.bytes[18], sector_.bytes[19]});
        break;
    case 0x11: {
        if (!expect(0)) break;
        const auto* track = track_at(last_position_);
        if (!track) { error(0x80); break; }
        const bool pregap = last_position_ < track->index1;
        const auto relative = to_msf(pregap ? track->index1 - last_position_ : last_position_ - track->index1);
        const auto absolute = to_msf(last_position_ + media::cd_leadin_frames);
        respond(acknowledge_irq, {bcd(track->number), static_cast<std::uint8_t>(pregap ? 0 : 1),
            relative[0], relative[1], relative[2], absolute[0], absolute[1], absolute[2]});
        break;
    }
    case 0x12:
        if (!expect(1)) break;
        if (!disc_ || parameters_[0] != 1) { error(0x80); break; }
        activity_ = Activity::stopped;
        begin_operation(100'000);
        break;
    case 0x13:
        if (!expect(0)) break;
        if (!disc_ || disc_->tracks().empty()) { error(0x80); break; }
        respond(acknowledge_irq, {stat, bcd(disc_->tracks().front().number), bcd(disc_->tracks().back().number)});
        break;
    case 0x14: {
        if (!expect(1)) break;
        if (!disc_) { error(0x80); break; }
        const auto track = from_bcd(parameters_[0]);
        if (!track || *track > disc_->tracks().size()) { error(0x10); break; }
        const auto frame = *track ? disc_->tracks()[*track - 1].index1 : disc_->leadout();
        const auto msf = to_msf(frame + media::cd_leadin_frames);
        respond(acknowledge_irq, {stat, msf[0], msf[1]});
        break;
    }
    case 0x15: case 0x16:
        if (!expect(0)) break;
        if (!disc_ || location_ >= disc_->leadout()) { error(0x80); break; }
        activity_ = Activity::seeking;
        reset_audio_stream();
        begin_operation(seek_delay());
        break;
    case 0x19:
        if (!expect(1)) break;
        if (parameters_[0] == 0x20) respond(acknowledge_irq, {0x95, 0x05, 0x16, 0xc1});
        else error(0x10);
        break;
    case 0x1a: case 0x1e:
        if (expect(0)) begin_operation(command_ == 0x1a ? 19'000 : 100'000);
        break;
    default: error(0x40); break;
    }
    command_pending_ = false;
    parameter_count_ = 0;
}

void Ps1Cdrom::complete_operation() {
    switch (next_response_) {
    case 0x1a: {
        if (!disc_) { respond(error_irq, {8, 0x40, 0, 0, 0, 0, 0, 0}); break; }
        const auto region = disc_->region();
        if (region == media::DiscRegion::unknown) { respond(error_irq, {0x0a, 0x80, 0, 0, 0, 0, 0, 0}); break; }
        const auto suffix = static_cast<std::uint8_t>(region == media::DiscRegion::north_america ? 'A'
            : region == media::DiscRegion::europe ? 'E' : 'I');
        respond(complete_irq, {drive_status(), 0, 0x20, 0, 'S', 'C', 'E', suffix});
        break;
    }
    case 0x08: motor_ = false; respond(complete_irq, {drive_status()}); break;
    case 0x07: case 0x0a: motor_ = disc_ != nullptr; respond(complete_irq, {drive_status()}); break;
    case 0x15: case 0x16:
        activity_ = Activity::stopped;
        location_pending_ = false;
        position_ = last_position_ = location_;
        motor_ = true;
        respond(complete_irq, {drive_status()});
        break;
    default:
        respond(complete_irq, {drive_status()});
        break;
    }
    next_response_ = 0;
}

void Ps1Cdrom::clock_sector() {
    const auto previous = track_at(last_position_);
    const auto next = track_at(position_);
    if (!next || (activity_ == Activity::playing && (mode_ & 2) && previous != next && position_ > last_position_)) {
        activity_ = Activity::stopped;
        respond(end_irq, {drive_status()});
        return;
    }
    media::DiscSector sector;
    if (!disc_->read_sector(position_, sector)) {
        activity_ = Activity::stopped;
        respond(error_irq, {static_cast<std::uint8_t>(drive_status() | 1), 0x80});
        return;
    }
    last_position_ = position_++;
    ++sectors_read_;
    sector_cycles_ = sector_period();
    sector_valid_ = true;
    sector_ = sector;
    if (activity_ == Activity::playing) {
        if (sector.audio) decode_audio(sector);
        if ((mode_ & 4) && last_position_ % 16 == 0) {
            const auto msf = to_msf(last_position_ + media::cd_leadin_frames);
            respond(ready_irq, {drive_status(), bcd(next->number), 1, msf[0], msf[1], msf[2], 0, 0});
        }
        return;
    }
    const bool xa_audio = sector.bytes[15] == 2 && (sector.bytes[18] & 0x44) == 0x44;
    if ((mode_ & 0x40) && xa_audio) {
        if (!(mode_ & 8) || (sector.bytes[16] == filter_file_ && sector.bytes[17] == filter_channel_))
            decode_audio(sector);
        return;
    }
    if (sector.audio) {
        if (!(mode_ & 1)) return;
        decode_audio(sector);
    }
    respond(ready_irq, {drive_status()});
}

void Ps1Cdrom::reset_audio_stream() {
    audio_.clear();
    xa_history_ = {};
    xa_ring_ = {};
    xa_phase_ = xa_position_ = 0;
}

void Ps1Cdrom::queue_audio(Stereo sample) {
    constexpr unsigned capacity = 16'384;
    if (audio_.size() < capacity) audio_.push_back(sample);
}

Ps1Cdrom::Stereo Ps1Cdrom::audio_sample() {
    if (audio_.empty()) return {};
    const auto s = audio_.front();
    audio_.pop_front();
    if (muted_) return {};
    return {clip((s[0] * static_cast<int>(volume_[0]) + s[1] * static_cast<int>(volume_[3])) >> 7),
            clip((s[0] * static_cast<int>(volume_[1]) + s[1] * static_cast<int>(volume_[2])) >> 7)};
}

void Ps1Cdrom::xa_sample(Stereo sample) {
    xa_ring_[xa_position_++ & 31] = sample;
    if (++xa_phase_ != 6) return;
    xa_phase_ = 0;
    for (unsigned phase = 0; phase < 7; ++phase) {
        std::array<int, 2> sums{};
        for (unsigned tap = 0; tap < 29; ++tap) {
            const auto& s = xa_ring_[(xa_position_ - tap - 1) & 31];
            for (unsigned side = 0; side < 2; ++side) sums[side] += (s[side] * xa_filter[tap][phase]) >> 15;
        }
        queue_audio({clip(sums[0]), clip(sums[1])});
    }
}

void Ps1Cdrom::decode_audio(const media::DiscSector& sector) {
    const auto& bytes = sector.bytes;
    if (sector.audio) {
        for (unsigned i = 0; i < bytes.size(); i += 4) {
            queue_audio({static_cast<std::int16_t>((unsigned(bytes[i]) << 8) | bytes[i + 1]),
                         static_cast<std::int16_t>((unsigned(bytes[i + 2]) << 8) | bytes[i + 3])});
        }
        return;
    }
    const bool stereo = (bytes[19] & 1) != 0;
    const bool half_rate = (bytes[19] & 4) != 0;
    const bool eight_bit = (bytes[19] & 16) != 0;
    constexpr std::array positive{0, 60, 115, 98};
    constexpr std::array negative{0, 0, -52, -55};
    for (unsigned group = 0; group < 18; ++group) {
        const auto* data = bytes.data() + 24 + group * 128;
        const unsigned units = eight_bit ? 4 : 8;
        const auto decode = [&](unsigned unit, unsigned sample, unsigned side) {
            const auto parameter = data[4 + unit];
            const unsigned shift = (parameter & 15) <= 12 ? parameter & 15 : 9;
            const auto filter = (parameter >> 4) & 3;
            const auto packed = data[16 + sample * 4 + (eight_bit ? unit : unit / 2)];
            const int value = eight_bit ? int(static_cast<std::int8_t>(packed)) * 256
                : (static_cast<int>(((packed >> ((unit & 1) * 4)) & 15) ^ 8) - 8) * 4096;
            auto& h = xa_history_[side];
            const auto decoded = clip((value >> shift) + ((h[0] * positive[filter] + h[1] * negative[filter] + 32) >> 6));
            h[1] = h[0];
            h[0] = decoded;
            return xa_muted_ ? std::int16_t{} : decoded;
        };
        for (unsigned unit = 0; unit < units; unit += stereo ? 2 : 1) {
            for (unsigned sample = 0; sample < 28; ++sample) {
                const auto left = decode(unit, sample, 0);
                const auto right = stereo ? decode(unit + 1, sample, 1) : left;
                xa_sample({left, right});
                if (half_rate) xa_sample({left, right});
            }
        }
    }
}

void Ps1Cdrom::request_data(bool enabled) {
    if (!enabled) {
        data_requested_ = false;
        data_index_ = data_size_ = 0;
        return;
    }
    if (!sector_valid_ || (data_requested_ && dma_request())) return;
    data_requested_ = true;
    const bool whole = (mode_ & 0x20) != 0;
    const auto start = sector_.audio ? 0u : whole ? 12u : sector_.bytes[15] == 2 ? 24u : 16u;
    data_size_ = sector_.audio ? media::cd_sector_bytes : whole ? 2340 : 2048;
    std::copy_n(sector_.bytes.begin() + start, data_size_, data_.begin());
    data_index_ = 0;
}

std::uint8_t Ps1Cdrom::read_data() {
    // Hardware pads oversized DMA reads with a repeat of a byte near the sector end.
    if (data_index_ < data_size_) return data_[data_index_++];
    if (data_size_ >= 8) return data_[data_size_ - ((mode_ & 0x20) ? 4 : 8)];
    return 0;
}

std::uint32_t Ps1Cdrom::dma_read() {
    std::uint32_t word = 0;
    for (unsigned i = 0; i < 4; ++i) word |= std::uint32_t{read_data()} << (i * 8);
    return word;
}
} // namespace rse::devices
