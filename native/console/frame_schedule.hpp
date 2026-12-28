// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "desktoparc.pb.h"
#include "frame_kind.hpp"
#include <chrono>
#include <optional>

namespace arc::console {
// Chooses the next picture of one display for its encoder. A new picture
// replaces the one that still waits for the frame rate limit, the quality
// preference or the send budget. Once the screen stands still, the last
// picture goes out a second time in better quality.
class FrameSchedule {
  public:
    using Clock = std::chrono::steady_clock;
    struct Job {
        // Encode the picture that waits, or else the last one again.
        bool fresh;
        encode::FrameKind kind;
    };
    FrameSchedule(const desktoparc::v1::EncoderSettings &settings, uint32_t refresh_mhz);

    // Call when the capture starts again. The pictures before it are gone.
    void restart() { waiting = shown = refined = false; }
    // Call before opening an encoder, then open it with frame_rate and bitrate.
    void open(uint64_t pixels);
    // The rate control of an encoder divides the bitrate by this frame rate for
    // as long as it is open.
    unsigned frame_rate() const { return opened; }
    // In kbit/s. It rises when fewer pictures than that share the bitrate.
    unsigned bitrate() const;

    void set_bitrate(unsigned value) { kbps = value; }
    void set_quality(desktoparc::v1::QualityPreference value) { quality = value; }
    void set_refresh(uint32_t mhz) {
        refresh = mhz < 500 ? 60 : (mhz + 500) / 1000;
        due.reset();
    }
    // Zero follows the display.
    void set_limit(unsigned value) {
        limit = value;
        due.reset();
    }
    void pause(bool value) { paused = value; }
    void request_keyframe() { keyframe = true; }

    void captured() { waiting = true; }
    // No picture waits and the stream is not paused, so a new picture can go
    // to the encoder at once.
    bool vacant() const { return !waiting && !paused; }
    std::optional<Job> next(Clock::time_point now);
    // When to call next without a new picture or a change of the settings
    Clock::time_point wake() const;

  private:
    unsigned refresh, limit, kbps;
    desktoparc::v1::QualityPreference quality;
    uint64_t pixels = 1;
    unsigned opened = 0;
    bool waiting = false, shown = false, refined = false, paused = false, keyframe = true;
    std::optional<Clock::time_point> due, encoded;

    unsigned full_rate() const { return limit ? std::min(limit, refresh) : refresh; }
    unsigned paced_rate() const;
    bool paced() const { return limit || paced_rate() < full_rate(); }
};
// The frame rate that the preference allows at this bitrate
unsigned quality_frame_rate(desktoparc::v1::QualityPreference quality, unsigned kbps, uint64_t pixels,
                            unsigned full_rate);
} // namespace arc::console
