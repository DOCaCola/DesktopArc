// SPDX-License-Identifier: MPL-2.0
#include "frame_schedule.hpp"
#include <algorithm>
#include <utility>

namespace arc::console {
namespace pb = desktoparc::v1;
using namespace std::chrono_literals;
using encode::FrameKind;
namespace {
// The screen stands still after this time without a new picture.
constexpr auto refinement_delay = 250ms;
} // namespace

unsigned quality_frame_rate(pb::QualityPreference quality, unsigned kbps, uint64_t pixels, unsigned full_rate) {
    if (quality == pb::QUALITY_PREFERENCE_SMOOTHNESS)
        return full_rate;
    const bool sharp = quality == pb::QUALITY_PREFERENCE_SHARPNESS;
    const double bits_per_pixel = sharp ? .1 : .04;
    const unsigned lowest = std::min(sharp ? 15u : 30u, full_rate);
    return unsigned(std::clamp<double>(kbps * 1000. / (double(pixels) * bits_per_pixel), lowest, full_rate));
}
FrameSchedule::FrameSchedule(const pb::EncoderSettings &settings, uint32_t refresh_mhz)
    : refresh(refresh_mhz < 500 ? 60 : (refresh_mhz + 500) / 1000), limit(settings.frame_rate_limit()),
      kbps(settings.bitrate_kbps()), quality(settings.quality()) {}
unsigned FrameSchedule::paced_rate() const {
    return quality_frame_rate(quality, kbps, pixels, full_rate());
}
void FrameSchedule::open(uint64_t size) {
    pixels = size;
    opened = full_rate();
    keyframe = true;
}
unsigned FrameSchedule::bitrate() const {
    return unsigned(uint64_t(kbps) * opened / paced_rate());
}
std::optional<FrameSchedule::Job> FrameSchedule::next(Clock::time_point now) {
    if (paused)
        return {};
    auto kind = [&] { return std::exchange(keyframe, false) ? FrameKind::Keyframe : FrameKind::Regular; };
    if (waiting) {
        if (paced()) {
            if (due && now < *due)
                return {};
            // The times follow a grid, so a late picture does not delay the
            // ones after it. A pause of the screen starts a new grid.
            const Clock::duration interval = std::chrono::microseconds(1'000'000 / paced_rate());
            due = (due && now - *due < interval ? *due : now) + interval;
        }
        waiting = refined = false;
        shown = true;
        encoded = now;
        return Job{true, kind()};
    }
    if (!shown)
        return {};
    if (keyframe) {
        refined = false;
        encoded = now;
        return Job{false, kind()};
    }
    if (!refined && now - *encoded >= refinement_delay) {
        refined = true;
        encoded = now;
        return Job{false, FrameKind::Refinement};
    }
    return {};
}
FrameSchedule::Clock::time_point FrameSchedule::wake() const {
    if (paused)
        return Clock::time_point::max();
    if (waiting)
        return paced() && due ? *due : Clock::time_point::min();
    if (shown && keyframe)
        return Clock::time_point::min();
    return shown && !refined ? *encoded + refinement_delay : Clock::time_point::max();
}
} // namespace arc::console
