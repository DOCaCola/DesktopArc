// SPDX-License-Identifier: MPL-2.0
#include "frame_schedule.hpp"
#include <iostream>
#include <source_location>
#include <stdexcept>

namespace {
using namespace arc::console;
using namespace std::chrono_literals;
using arc::encode::FrameKind;
namespace pb = desktoparc::v1;
constexpr uint64_t qhd = 2560 * 1440;
void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("schedule assertion at line " + std::to_string(where.line()));
}
pb::EncoderSettings settings(unsigned kbps, unsigned limit = 0,
                             pb::QualityPreference quality = pb::QUALITY_PREFERENCE_SMOOTHNESS) {
    pb::EncoderSettings result;
    result.set_bitrate_kbps(kbps);
    result.set_frame_rate_limit(limit);
    result.set_quality(quality);
    return result;
}
bool same(std::optional<FrameSchedule::Job> job, bool fresh, FrameKind kind) {
    return job && job->fresh == fresh && job->kind == kind;
}
void frame_rates() {
    constexpr auto smooth = pb::QUALITY_PREFERENCE_SMOOTHNESS, balanced = pb::QUALITY_PREFERENCE_BALANCED,
                   sharp = pb::QUALITY_PREFERENCE_SHARPNESS;
    check(quality_frame_rate(smooth, 500, qhd, 60) == 60);
    check(quality_frame_rate(balanced, 20000, qhd, 60) == 60);
    check(quality_frame_rate(balanced, 6000, qhd, 60) == 40);
    check(quality_frame_rate(balanced, 1000, qhd, 60) == 30);
    check(quality_frame_rate(sharp, 10000, qhd, 60) == 27);
    check(quality_frame_rate(sharp, 1000, qhd, 60) == 15);
    check(quality_frame_rate(sharp, 1000, qhd, 10) == 10);
}
void encoder_rates() {
    // An encoder at 60 pictures per second gets 40 of them.
    FrameSchedule schedule(settings(6000, 0, pb::QUALITY_PREFERENCE_BALANCED), 59940);
    schedule.open(qhd);
    check(schedule.frame_rate() == 60 && schedule.bitrate() == 9000);
    schedule.set_quality(pb::QUALITY_PREFERENCE_SMOOTHNESS);
    check(schedule.bitrate() == 6000);
    schedule.set_limit(20);
    schedule.set_bitrate(3000);
    check(schedule.frame_rate() == 60 && schedule.bitrate() == 9000);
    schedule.open(qhd);
    check(schedule.frame_rate() == 20 && schedule.bitrate() == 3000);
    check(FrameSchedule(settings(1), 0).next({}) == std::nullopt);
}
void still_screen() {
    FrameSchedule schedule(settings(8000), 60000);
    schedule.open(qhd);
    auto now = FrameSchedule::Clock::time_point{} + 1h;
    check(!schedule.next(now) && schedule.wake() == FrameSchedule::Clock::time_point::max());
    schedule.captured();
    check(schedule.wake() <= now && same(schedule.next(now), true, FrameKind::Keyframe));
    schedule.captured();
    check(same(schedule.next(now += 1ms), true, FrameKind::Regular));
    check(!schedule.next(now + 249ms) && schedule.wake() == now + 250ms);
    check(same(schedule.next(now += 250ms), false, FrameKind::Refinement));
    check(!schedule.next(now += 10s) && schedule.wake() == FrameSchedule::Clock::time_point::max());

    // A lost picture on a still screen
    schedule.request_keyframe();
    check(schedule.wake() <= now && same(schedule.next(now), false, FrameKind::Keyframe));
    check(same(schedule.next(now += 250ms), false, FrameKind::Refinement));

    // The newest picture leaves as soon as the budget allows it.
    schedule.pause(true);
    schedule.captured();
    schedule.request_keyframe();
    check(!schedule.next(now += 1s) && schedule.wake() == FrameSchedule::Clock::time_point::max());
    schedule.pause(false);
    check(schedule.wake() <= now && same(schedule.next(now), true, FrameKind::Keyframe));

    // Nothing to repeat after a new start of the capture
    schedule.restart();
    schedule.request_keyframe();
    check(!schedule.next(now += 1s));
}
void frame_limit() {
    FrameSchedule schedule(settings(8000, 50), 60000);
    schedule.open(qhd);
    const auto start = FrameSchedule::Clock::time_point{} + 1h;
    auto at = [&](auto time) {
        schedule.captured();
        return bool(schedule.next(start + time));
    };
    check(at(0ms) && !at(17ms) && schedule.wake() == start + 20ms);
    // A late picture does not move the ones after it.
    check(at(25ms) && !at(39ms) && at(40ms));
    // After a pause the next one is a whole interval away again.
    check(at(100ms) && !at(119ms) && at(120ms));
    unsigned count = 0;
    for (int ms = 1000; ms < 2000; ++ms)
        count += at(std::chrono::milliseconds(ms));
    check(count == 50);
    schedule.set_limit(0);
    check(at(2000ms) && at(2001ms));
}
} // namespace
int main() try {
    frame_rates();
    encoder_rates();
    still_screen();
    frame_limit();
    std::cout << "Frame schedule passed\n";
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
