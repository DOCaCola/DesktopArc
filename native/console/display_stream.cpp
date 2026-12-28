// SPDX-License-Identifier: MPL-2.0
#include "display_stream.hpp"
#include "diagnostic.hpp"
#include <algorithm>
#include <array>
#include <utility>

namespace arc::console {
namespace pb = desktoparc::v1;
using namespace std::chrono_literals;
namespace {
// The capture and the encoder wait separately. A wait for one of them hides
// the other for this time at most.
constexpr auto longest_wait = 15ms;
// A display is missing for a moment while its mode changes.
constexpr auto removed_after = 5s;
constexpr auto open_again_after = 200ms;
constexpr auto report_interval = 1s;
constexpr size_t kept_times = 240;

uint32_t scale(int32_t position, uint32_t size) {
    const uint64_t last = std::max(size, 2u) - 1;
    return uint32_t(uint64_t(std::clamp<int64_t>(position, 0, int64_t(last))) * 65535 / last);
}
} // namespace

DisplayStream::DisplayStream(uint64_t id, pb::StreamTarget display, pb::EncoderSettings encoder,
                             OpenScreens screens, StreamSink receiver)
    : stream_id(id), target(std::move(display)), settings(std::move(encoder)),
      sink(std::move(receiver)), schedule(settings, 0), encode_times(kept_times) {
    thread = std::thread([this, screens = std::move(screens)] { run(screens); });
}
DisplayStream::~DisplayStream() {
    update([&] { stopped = true; });
    thread.join();
}
void DisplayStream::fail(pb::ErrorCode code, const std::string &message) const {
    pb::AgentEvent event;
    auto &error = *event.mutable_error();
    error.set_code(code);
    error.set_stream_id(stream_id);
    error.set_display(target.display());
    error.set_message(message);
    sink.event(std::move(event));
}
void DisplayStream::run(const OpenScreens &open_screens) try {
    const auto screens = open_screens();
    // An encoder that failed stays out, also after the display opens again.
    size_t choice = 0;
    while (auto screen = open(*screens)) {
        auto candidates = screens->encoders(*screen);
        std::erase_if(candidates, [&](const encode::Candidate &candidate) {
            const auto &offered = candidate.capability;
            return offered.codec() != settings.codec() || offered.bit_depth() != settings.bit_depth() ||
                   offered.chroma() != settings.chroma();
        });
        if (!stream(*screen, candidates, choice))
            return;
    }
} catch (const std::exception &error) {
    fail(pb::ERROR_CODE_ENCODER_FAILED, diagnostic(error));
}
// Empty when the stream ends.
std::unique_ptr<capture::Capture> DisplayStream::open(Screens &screens) {
    std::optional<Clock::time_point> missing;
    for (;;) {
        try {
            auto opened = screens.open(target.device_name(), settings.bit_depth() > 8);
            refresh_mhz = opened.refresh_mhz;
            scale_percent = opened.scale_percent;
            std::lock_guard lock(mutex);
            schedule.set_refresh(refresh_mhz);
            return std::move(opened.capture);
        } catch (const capture::NoOutput &) {
            if (!missing)
                missing = Clock::now();
            if (Clock::now() - *missing >= removed_after) {
                fail(pb::ERROR_CODE_DISPLAY_UNAVAILABLE, "the display was removed while streaming");
                return {};
            }
        } catch (const std::exception &) {
            // The desktop switches or the display changes its mode.
        }
        std::unique_lock lock(mutex);
        if (changed.wait_for(lock, open_again_after, [&] { return stopped; }))
            return {};
    }
}
std::unique_ptr<encode::Encoder> DisplayStream::open_encoder(capture::Capture &screen,
                                                             const encode::Candidate &candidate, unsigned &bitrate) {
    encode::Settings wanted{.width = screen.width(),
                            .height = screen.height(),
                            .frame_rate = 0,
                            .bitrate_kbps = 0,
                            .bit_depth = settings.bit_depth(),
                            .chroma = settings.chroma(),
                            .hdr = screen.hdr()};
    {
        std::lock_guard lock(mutex);
        schedule.open(uint64_t(wanted.width) * wanted.height);
        wanted.frame_rate = schedule.frame_rate();
        wanted.bitrate_kbps = bitrate = schedule.bitrate();
    }
    auto encoder = candidate.open(
        screen.device(), screen.context(), wanted,
        {[this](const encode::Encoded &video) { deliver(video); }, [this] { update([] {}); }});
    pb::AgentEvent event;
    auto &started = *event.mutable_stream_started();
    started.set_stream_id(stream_id);
    started.set_display(target.display());
    started.set_codec(settings.codec());
    started.set_width_px(wanted.coded_width());
    started.set_height_px(wanted.coded_height());
    started.set_refresh_mhz(refresh_mhz);
    started.set_encoder_name(candidate.capability.name());
    started.set_chroma(settings.chroma());
    started.set_bit_depth(settings.bit_depth());
    started.set_hdr(wanted.hdr);
    sink.event(std::move(event));
    return encoder;
}
// Returns how many milliseconds to wait for the capture, or nothing when the
// stream ends. It only waits there if a new picture could go to the encoder at
// once. Otherwise it waits here for the encoder or a change of the settings.
std::optional<uint32_t> DisplayStream::wait(bool ready) {
    std::unique_lock lock(mutex);
    const auto now = Clock::now();
    auto until = now + longest_wait;
    if (ready)
        until = std::clamp(schedule.wake(), now, until);
    const bool vacant = ready && schedule.vacant();
    if (!vacant && until > now)
        changed.wait_until(lock, until, [&] { return signal; });
    signal = false;
    if (stopped)
        return {};
    return vacant ? uint32_t(std::chrono::ceil<std::chrono::milliseconds>(until - now).count()) : 0;
}
// Returns true when the display has to be opened again, false when the stream
// ends.
bool DisplayStream::stream(capture::Capture &screen, const std::vector<encode::Candidate> &candidates,
                           size_t &choice) {
    ID3D11Texture2D *waiting = nullptr, *shown = nullptr;
    uint64_t captured_at = 0;
    {
        std::lock_guard lock(mutex);
        schedule.restart();
    }
    std::string reason = "no encoder for this format";
    for (; choice < candidates.size(); ++choice) {
        const auto &candidate = candidates[choice];
        unsigned bitrate;
        try {
            const auto encoder = open_encoder(screen, candidate, bitrate);
            for (;;) {
                const auto timeout = wait(encoder->ready());
                if (!timeout)
                    return false;
                std::optional<capture::Captured> captured;
                try {
                    captured = screen.next_frame(*timeout);
                } catch (const std::exception &) {
                    return true;
                }
                if (captured) {
                    show_pointer(*captured, screen);
                    if (captured->picture) {
                        waiting = captured->picture;
                        captured_at = captured->time;
                        std::lock_guard lock(mutex);
                        schedule.captured();
                    }
                }
                if (encoder->ready()) {
                    std::unique_lock lock(mutex);
                    const auto job = schedule.next(Clock::now());
                    const auto wanted = schedule.bitrate();
                    lock.unlock();
                    if (job) {
                        if (job->fresh)
                            shown = waiting;
                        else
                            captured_at = sink.now();
                        if (wanted != bitrate)
                            encoder->set_bitrate(bitrate = wanted);
                        encoder->encode(*shown, captured_at, job->kind);
                    }
                }
                report(candidate.capability.name());
            }
        } catch (const std::exception &error) {
            if (screen.device_lost())
                return true;
            // The next encoder starts with the picture on the screen.
            reason = candidate.capability.name() + ": " + diagnostic(error);
        }
    }
    fail(pb::ERROR_CODE_ENCODER_FAILED, reason);
    return false;
}
void DisplayStream::deliver(const encode::Encoded &video) {
    const ipc::Frame frame{.kind = ipc::Kind::Video,
                           .display = uint8_t(target.display()),
                           .keyframe = video.keyframe,
                           .codec = uint8_t(settings.codec()),
                           .capture_us = video.captured,
                           .encode_start_us = video.started,
                           .encode_end_us = video.finished,
                           .data = {video.data.begin(), video.data.end()},
                           .stream_id = stream_id};
    const bool written = sink.video(frame) == ipc::WriteResult::Written;
    {
        std::lock_guard lock(mutex);
        encode_times.push(video.finished - video.started);
        ++pictures;
        // The clients miss this picture, so the next one must not refer to it.
        if (!written)
            schedule.request_keyframe();
    }
    if (!written) {
        pb::AgentEvent event;
        event.set_frame_dropped(target.display());
        sink.event(std::move(event));
    }
}
void DisplayStream::show_pointer(const capture::Captured &captured, const capture::Capture &screen) const {
    if (captured.shape) {
        const auto &shape = *captured.shape;
        // The same pixels have another size on the client if the host drew
        // them for another scale.
        std::array<uint8_t, 4> percent;
        for (size_t i = 0; i < percent.size(); ++i)
            percent[i] = uint8_t(scale_percent >> 8 * i);
        pb::AgentEvent event;
        auto &cursor = *event.mutable_cursor();
        cursor.set_hash(capture::extend_hash(shape.hash, percent));
        cursor.set_width(shape.width);
        cursor.set_height(shape.height);
        cursor.set_hotspot_x(shape.hotspot_x);
        cursor.set_hotspot_y(shape.hotspot_y);
        cursor.set_argb(shape.argb.data(), shape.argb.size());
        cursor.set_inversion_mask(shape.inversion_mask.data(), shape.inversion_mask.size());
        cursor.set_scale_percent(scale_percent);
        sink.event(std::move(event));
    }
    if (captured.position) {
        const auto input = sink.pointer();
        pb::AgentEvent event;
        auto &position = *event.mutable_cursor_position();
        position.set_display(target.display());
        position.set_x(scale(captured.position->x, screen.width()));
        position.set_y(scale(captured.position->y, screen.height()));
        position.set_visible(captured.position->visible);
        position.set_suppressed(input.suppressed);
        position.set_last_pointer_sequence(input.sequence);
        sink.event(std::move(event));
    }
}
void DisplayStream::report(const std::string &encoder) {
    const auto now = Clock::now();
    if (now - reported < report_interval)
        return;
    reported = now;
    pb::AgentEvent event;
    auto &statistics = *event.mutable_encoder_statistics();
    {
        std::lock_guard lock(mutex);
        const auto times = encode_times.percentiles();
        statistics.set_encode_p50_us(uint32_t(times.p50));
        statistics.set_encode_p95_us(uint32_t(times.p95));
        statistics.set_frames(std::exchange(pictures, 0));
    }
    statistics.set_stream_id(stream_id);
    statistics.set_display(target.display());
    statistics.set_encoder_name(encoder);
    sink.event(std::move(event));
}
} // namespace arc::console
