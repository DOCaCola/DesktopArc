// SPDX-License-Identifier: MPL-2.0
#include "sessions.hpp"
#include "display.hpp"
#include "log.hpp"

namespace arc::host {
namespace {
ServiceResponse unavailable(std::string reason, pb::ErrorCode code = pb::ERROR_CODE_DISPLAY_UNAVAILABLE) {
    log::write(log::Level::Warning, reason);
    pb::ControlMessage message;
    message.mutable_error()->set_code(code);
    message.mutable_error()->set_message(std::move(reason));
    return {{std::move(message)}, {}};
}
uint32_t bitrate(const pb::StreamSettings &settings, uint32_t estimate) {
    auto limit = settings.bandwidth_kbps();
    if (limit && settings.bandwidth_mode() == pb::BANDWIDTH_MODE_FIXED)
        estimate = limit;
    if (limit && settings.bandwidth_mode() == pb::BANDWIDTH_MODE_AUTOMATIC_WITH_LIMIT)
        estimate = std::min(limit, estimate);
    return std::clamp(estimate, 300u, 200000u);
}
} // namespace

ServiceResponse offline() {
    return unavailable("The console agent is unavailable. Waiting for the Windows desktop to return.",
                       pb::ERROR_CODE_AGENT_UNAVAILABLE);
}
bool Sessions::send(pb::AgentCommand command) {
    // A closed queue belongs to the departing agent. Its writer will wake
    // the supervisor. Never replay commands or input into the next queue.
    return commands && commands->enqueue(std::move(command));
}
void Sessions::release_held() {
    held_keys.clear();
    held_buttons.clear();
}
void Sessions::console_changed(std::shared_ptr<AgentCommands> next, const pb::AgentReady &ready) {
    if (next && commands == next) {
        inventory = ready;
        return;
    }
    commands = std::move(next);
    if (!commands) {
        previous_session = inventory.session_id();
        inventory.Clear();
        if (streaming) {
            auto &viewer = viewers.at(*streaming);
            viewer.interrupted = true;
            viewer.failed = true;
            viewer.statistics_at.reset();
        }
        return;
    }
    inventory = ready;
    // The old process might have died between down and up. Only release
    // controls on the same desktop, never inject them into another session.
    if (previous_session == ready.session_id() && (!held_keys.empty() || !held_buttons.empty())) {
        pb::AgentCommand command;
        auto records = command.mutable_input()->mutable_records();
        auto up = [&](Input::Kind kind, uint16_t code) {
            auto bytes = Input{kind, max_displays, code}.encode();
            records->append(reinterpret_cast<const char *>(bytes.data()), bytes.size());
        };
        for (auto key : held_keys)
            up(Input::KeyUp, key);
        for (auto button : held_buttons)
            up(Input::ButtonUp, button);
        send(std::move(command));
    }
    release_held();
}
ServiceResponse Sessions::offer() {
    if (!commands)
        return offline();
    if (inventory.monitors().empty())
        return unavailable("No monitors are active on the Windows desktop.");
    if (inventory.encoders().empty())
        return unavailable("No video encoder is available on the Windows desktop.", pb::ERROR_CODE_ENCODER_FAILED);
    pb::ControlMessage reply;
    auto offer = reply.mutable_display_offer();
    offer->add_modes(pb::DISPLAY_MODE_HOST_DISPLAYS);
    offer->set_virtual_display_absence(pb::VIRTUAL_DISPLAY_ABSENCE_TURNED_OFF);
    *offer->mutable_monitors() = inventory.monitors();
    return {{std::move(reply)}, {}};
}
ServiceResponse Sessions::resume(ConnectionId id) {
    if (!commands)
        return offline();
    auto &viewer = viewers.at(id);
    if (streaming == id) {
        if (viewer.interrupted)
            return start(id, viewer.request, true);
        pb::ControlMessage update;
        *update.mutable_display_status() = status(viewer);
        return {{std::move(update)}, {}};
    }
    if (viewer.offered)
        return offer();
    return {};
}

pb::DisplayStatus Sessions::status(const Viewer &viewer) const {
    pb::DisplayStatus layout;
    layout.set_mode(viewer.request.mode());
    *layout.mutable_monitors() = inventory.monitors();
    *layout.add_displays() = viewer.track;
    return layout;
}

ServiceResponse Sessions::start(ConnectionId id, pb::DisplayRequest request, bool restoring) {
    if (!commands)
        return offline();
    const bool retry = streaming == id && viewers.at(id).failed;
    if (streaming && !retry)
        return unavailable("a display stream is already running");
    if (request.mode() != pb::DISPLAY_MODE_HOST_DISPLAYS || request.host_monitor_indexes_size() > 1)
        return unavailable("choose one host monitor");
    auto &viewer = viewers.at(id);
    const auto &monitors = inventory.monitors();
    auto monitor = std::ranges::find_if(monitors, [&](const auto &screen) {
        return request.host_monitor_indexes_size() ? request.host_monitor_indexes(0) == screen.index()
                                                   : screen.primary();
    });
    if (monitor == monitors.end())
        return unavailable("the requested monitor is unavailable");
    if (inventory.encoders().empty())
        return unavailable("No video encoder is available on the Windows desktop.", pb::ERROR_CODE_ENCODER_FAILED);
    std::vector<pb::CodecCapability> encoders(inventory.encoders().begin(), inventory.encoders().end());
    std::vector<pb::CodecCapability> decoders(viewer.hello.codecs().begin(), viewer.hello.codecs().end());
    auto available = std::span<const pb::CodecCapability>(encoders);
    std::vector<pb::CodecCapability> compatible;
    if (retry) {
        const auto &track = viewer.track;
        for (const auto &encoder : encoders)
            if (encoder.codec() == track.codec() && encoder.chroma() == track.chroma() &&
                encoder.bit_depth() == track.bit_depth())
                compatible.push_back(encoder);
        available = compatible;
    }
    auto codec = display::choose(available, decoders, viewer.hello.preferred_codec(),
                                 monitor->width_px(), monitor->height_px());
    const bool replace_track = retry && !codec;
    if (replace_track)
        codec = display::choose(encoders, decoders, viewer.hello.preferred_codec(),
                                monitor->width_px(), monitor->height_px());
    if (!codec)
        return unavailable("no common codec for this monitor at its native size");
    if (replace_track && restoring) {
        ServiceResponse response;
        response.reselect = std::move(request);
        return response;
    }

    pb::AgentCommand command;
    auto start = command.mutable_start_stream();
    auto target = start->add_targets();
    target->set_device_name(monitor->device_name());
    target->set_width_px(monitor->width_px());
    target->set_height_px(monitor->height_px());
    target->set_is_virtual(monitor->is_virtual());
    auto encoder = start->mutable_encoder();
    encoder->set_codec(codec->codec());
    encoder->set_chroma(codec->chroma());
    encoder->set_bit_depth(codec->bit_depth());
    encoder->set_quality(viewer.settings.quality());
    encoder->set_bitrate_kbps(bitrate(viewer.settings, viewer.rate));
    encoder->set_frame_rate_limit(viewer.settings.frame_rate_limit());

    pb::ControlMessage reply;
    auto layout = reply.mutable_display_status();
    layout->set_mode(request.mode());
    *layout->mutable_monitors() = monitors;
    auto screen = layout->add_displays();
    const auto stream_id = next_stream++;
    if (replace_track)
        screen->set_mid("screen-" + std::to_string(stream_id));
    else
        screen->set_mid(retry ? viewer.track.mid() : "screen");
    screen->set_monitor_index(monitor->index());
    screen->set_width_px(monitor->width_px() & ~1u);
    screen->set_height_px(monitor->height_px() & ~1u);
    screen->set_refresh_mhz(monitor->refresh_mhz());
    screen->set_is_virtual(monitor->is_virtual());
    screen->set_codec(codec->codec());
    screen->set_chroma(codec->chroma());
    screen->set_bit_depth(codec->bit_depth());
    screen->set_encoder_name(codec->name());

    start->set_stream_id(stream_id);
    std::optional<MediaFeed> feed;
    if (!retry || replace_track)
        feed = media.attach(1, true);
    if (!send(std::move(command)))
        return offline();
    viewer.request = std::move(request);
    viewer.track = *screen;
    viewer.statistics_at.reset();
    viewer.failed = false;
    viewer.interrupted = false;
    if (retry)
        pause(viewer);
    if (!feed) {
        log::write(log::Level::Info, "resuming connection " + std::to_string(id) +
                   " stream " + std::to_string(stream_id) + " without a new offer");
        return {{std::move(reply)}, {}, 1, {}, stream_id};
    }
    log::write(log::Level::Info, "media offer for connection " + std::to_string(id) +
               " stream " + std::to_string(stream_id));
    streaming = id;
    return {{std::move(reply)}, std::move(feed), 1,
            [this, id](const auto &report) { feedback(viewers.at(id), report); }, stream_id};
}
void Sessions::pause(const Viewer &viewer) {
    pb::AgentCommand command;
    command.mutable_pause_capture()->set_paused(viewer.paused || viewer.network_paused);
    send(std::move(command));
}
void Sessions::feedback(Viewer &viewer, const ipc::VideoFeedback &report) {
    if (viewer.failed) {
        viewer.network_paused = report.paused();
        return;
    }
    if (viewer.network_paused != report.paused()) {
        viewer.network_paused = report.paused();
        pause(viewer);
    }
    viewer.round_trip_us = report.round_trip_us();
    viewer.loss_fraction = report.loss_fraction();
    const auto previous = bitrate(viewer.settings, viewer.rate);
    viewer.rate = report.bitrate_kbps();
    const auto target = bitrate(viewer.settings, viewer.rate);
    if (target != previous) {
        pb::AgentCommand rate;
        rate.mutable_set_bitrate()->set_bitrate_kbps(target);
        send(std::move(rate));
    }
    if (report.keyframe()) {
        pb::AgentCommand refresh;
        refresh.mutable_request_keyframe()->set_display(report.display());
        send(std::move(refresh));
    }
}
ServiceResponse Sessions::dispatch(ConnectionId id, pb::ControlMessage message) {
    auto &viewer = viewers.at(id);
    if (message.has_stream_settings()) {
        viewer.settings = message.stream_settings();
        if (!viewer.offered) {
            viewer.offered = true;
            return offer();
        }
        if (streaming == id && !viewer.failed) {
            pb::AgentCommand rate, quality, limit;
            rate.mutable_set_bitrate()->set_bitrate_kbps(bitrate(viewer.settings, viewer.rate));
            quality.set_quality_preference(viewer.settings.quality());
            limit.set_frame_rate_limit(viewer.settings.frame_rate_limit());
            send(std::move(rate));
            send(std::move(quality));
            send(std::move(limit));
        }
    } else if (message.has_display_request()) {
        return start(id, message.display_request());
    } else if (message.has_video_pause() && streaming == id && message.video_pause().display() == 0) {
        viewer.paused = message.video_pause().paused();
        if (!viewer.failed)
            pause(viewer);
    }
    return {};
}
void Sessions::action(ConnectionId id, Action action) {
    if (auto login = std::get_if<SignedIn>(&action)) {
        viewers[id].hello = std::move(login->client_hello);
        log::write(log::Level::Info, "client signed in");
    } else if (auto denied = std::get_if<Denied>(&action)) {
        log::write(log::Level::Warning, "sign-in declined " + std::to_string(denied->reason.code));
    } else if (std::holds_alternative<InputReleased>(action)) {
        pb::AgentCommand release;
        release.set_release_all_input(true);
        if (send(std::move(release)))
            release_held();
    }
}
void Sessions::input(ConnectionId, std::span<const Input> records) {
    if (!commands)
        return;
    pb::AgentCommand command;
    auto buffer = command.mutable_input()->mutable_records();
    for (auto &record : records) {
        switch (record.kind) {
        case Input::KeyDown: held_keys.insert(record.code); break;
        case Input::KeyUp: held_keys.erase(record.code); break;
        case Input::ButtonDown: held_buttons.insert(record.code); break;
        case Input::ButtonUp: held_buttons.erase(record.code); break;
        case Input::ReleaseAll: release_held(); break;
        }
        auto bytes = record.encode();
        buffer->append(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    }
    send(std::move(command));
}
std::optional<pb::DisplayStatus> Sessions::stream_started(ConnectionId id, const pb::StreamStarted &started) {
    log::write(log::Level::Info, "screen started with " + started.encoder_name());
    auto &viewer = viewers.at(id);
    auto &track = viewer.track;
    track.set_width_px(started.width_px());
    track.set_height_px(started.height_px());
    track.set_refresh_mhz(started.refresh_mhz());
    track.set_encoder_name(started.encoder_name());
    track.set_hdr(started.hdr());
    return status(viewer);
}
void Sessions::stream_failed(ConnectionId id, const pb::AgentError &error) {
    if (streaming != id || error.display() != 0)
        return;
    auto &viewer = viewers.at(id);
    log::write(log::Level::Error, error.message());
    viewer.failed = true;
    viewer.interrupted = error.code() == pb::ERROR_CODE_DISPLAY_UNAVAILABLE;
    viewer.network_paused = false;
    // The client may have lost its picture before it could send any ups.
    pb::AgentCommand release;
    release.set_release_all_input(true);
    if (send(std::move(release)))
        release_held();
    pb::AgentCommand stop;
    stop.set_stop_stream(true);
    send(std::move(stop));
}
std::optional<pb::HostStatistics> Sessions::statistics(ConnectionId id, const pb::EncoderStatistics &sample,
                                                        Time now) {
    if (streaming != id || sample.display() != 0)
        return std::nullopt;
    auto &viewer = viewers.at(id);
    if (viewer.failed)
        return std::nullopt;
    pb::HostStatistics report;
    report.set_display(sample.display());
    report.set_encoder_name(sample.encoder_name());
    report.set_frame_rate(sample.frames());
    report.set_encode_p50_us(sample.encode_p50_us());
    report.set_encode_p95_us(sample.encode_p95_us());
    report.set_target_kbps(bitrate(viewer.settings, viewer.rate));
    report.set_estimate_kbps(viewer.rate);
    report.set_round_trip_us(viewer.round_trip_us);
    report.set_loss_fraction(viewer.loss_fraction);
    // The first sample sets the boundary. It can include pictures from
    // startup or the previous stream, so never report a rate for it.
    const auto bytes = media.take_video_bytes(uint8_t(sample.display()));
    if (auto since = std::exchange(viewer.statistics_at, now)) {
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - *since).count();
        report.set_actual_kbps(uint32_t(bytes * 8 / std::max<int64_t>(1, ms)));
    }
    return report;
}
void Sessions::release(ConnectionId id) noexcept {
    viewers.erase(id);
    if (streaming == id) {
        streaming.reset();
        pb::AgentCommand stop, reset;
        stop.set_stop_stream(true);
        reset.set_reset_input(true);
        send(std::move(stop));
        if (send(std::move(reset)))
            release_held();
        log::write(log::Level::Info, "screen session ended");
    }
}
} // namespace arc::host
