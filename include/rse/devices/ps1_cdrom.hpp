// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <rse/media/ps1_disc.hpp>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <deque>

namespace rse::devices {

// Host registers, drive commands and sector delivery of a closed PlayStation drive.
class Ps1Cdrom {
public:
    // The optional image outlives the drive. Reset has no host I/O side effects.
    explicit Ps1Cdrom(media::Ps1Disc* disc = nullptr);
    void reset();
    [[nodiscard]] std::uint8_t read(unsigned port);
    void write(unsigned port, std::uint8_t value);
    void clock();
    [[nodiscard]] bool irq() const { return (interrupt_flags_ & interrupt_enable_) != 0; }
    [[nodiscard]] bool dma_request() const { return data_index_ < data_size_; }
    std::uint32_t dma_read();
    [[nodiscard]] unsigned sectors_read() const { return sectors_read_; }
    using Stereo = std::array<std::int16_t, 2>;
    Stereo audio_sample();

private:
    enum class Activity { stopped, reading, seeking, playing };
    void respond(unsigned interrupt, std::initializer_list<std::uint8_t> response);
    void complete_command();
    void complete_operation();
    void clock_sector();
    void decode_audio(const media::DiscSector& sector);
    void xa_sample(Stereo sample);
    void queue_audio(Stereo sample);
    void reset_audio_stream();
    void request_data(bool enabled);
    std::uint8_t read_data();
    [[nodiscard]] std::uint8_t drive_status() const;
    [[nodiscard]] unsigned sector_period() const;
    [[nodiscard]] unsigned seek_delay() const;
    [[nodiscard]] const media::DiscTrack* track_at(unsigned lba) const;

    media::Ps1Disc* disc_;

    std::array<std::uint8_t, 16> parameters_{}, response_{};
    unsigned parameter_count_{}, response_size_{}, response_index_{};
    unsigned index_{}, interrupt_flags_{}, interrupt_enable_{};
    unsigned command_{}, next_response_{}, command_cycles_{}, operation_cycles_{}, irq_recovery_{};
    bool command_pending_{};
    unsigned mode_{}, filter_file_{}, filter_channel_{};
    bool motor_{}, location_pending_{}, sector_valid_{}, data_requested_{};
    unsigned location_{}, position_{}, last_position_{}, sector_cycles_{}, sectors_read_{};
    Activity activity_{};
    media::DiscSector sector_{};
    std::array<std::uint8_t, media::cd_sector_bytes> data_{};
    unsigned data_index_{}, data_size_{};
    std::deque<Stereo> audio_;
    std::array<unsigned, 4> volume_{128, 0, 128, 0}, pending_volume_{128, 0, 128, 0};
    std::array<std::array<int, 2>, 2> xa_history_{};
    std::array<Stereo, 32> xa_ring_{};
    unsigned xa_position_{}, xa_phase_{};
    bool muted_{}, xa_muted_{};
};

} // namespace rse::devices
