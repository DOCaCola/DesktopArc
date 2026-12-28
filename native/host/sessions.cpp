// SPDX-License-Identifier: MPL-2.0
#include "sessions.hpp"
#include "display.hpp"
#include "log.hpp"

namespace arc::host {
namespace {
ServiceResponse unavailable(std::string reason) {
    log::write(log::Level::Warning, reason);
    pb::ControlMessage message;
    message.mutable_error()->set_code(pb::ERROR_CODE_DISPLAY_UNAVAILABLE);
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

void Sessions::send(pb::AgentCommand command) {
    if (!commands->enqueue(std::move(command)))
        throw std::runtime_error("agent command delivery failed");
}

void Sessions::event(const pb::AgentEvent &event) {
    if (event.has_monitors_changed()) {
        std::lock_guard lock(inventory_lock);
        *inventory.mutable_monitors() = event.monitors_changed().monitors();
    } else if (event.has_error()) {
        log::write(log::Level::Error, event.error().message());
    }
}

ServiceResponse Sessions::start(ConnectionId id, const pb::DisplayRequest &request) {
    const bool retry = streaming == id && viewers.at(id).failed;
    if (streaming && !retry)
        return unavailable("a display stream is already running");
    if (request.mode() != pb::DISPLAY_MODE_HOST_DISPLAYS || request.host_monitor_indexes_size() > 1)
        return unavailable("choose one host monitor");
    auto &viewer = viewers.at(id);
    std::lock_guard lock(inventory_lock);
    const auto &monitors = inventory.monitors();
    auto monitor = std::ranges::find_if(monitors, [&](const auto &screen) {
        return request.host_monitor_indexes_size() ? request.host_monitor_indexes(0) == screen.index()
                                                   : screen.primary();
    });
    if (monitor == monitors.end())
        return unavailable("the requested monitor is unavailable");
    std::vector<pb::CodecCapability> encoders(inventory.encoders().begin(), inventory.encoders().end());
    std::vector<pb::CodecCapability> decoders(viewer.hello.codecs().begin(), viewer.hello.codecs().end());
    auto codec = display::choose(encoders, decoders, viewer.hello.preferred_codec(),
                                 monitor->width_px(), monitor->height_px());
    if (!codec)
        return unavailable("no common codec for this monitor at its native size");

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
    screen->set_mid("screen");
    screen->set_monitor_index(monitor->index());
    screen->set_width_px(monitor->width_px() & ~1u);
    screen->set_height_px(monitor->height_px() & ~1u);
    screen->set_refresh_mhz(monitor->refresh_mhz());
    screen->set_is_virtual(monitor->is_virtual());
    screen->set_codec(codec->codec());
    screen->set_chroma(codec->chroma());
    screen->set_bit_depth(codec->bit_depth());
    screen->set_encoder_name(codec->name());

    if (retry && codec->codec() != viewer.codec)
        return unavailable("the selected monitor needs a different video codec");
    const auto stream_id = next_stream++;
    start->set_stream_id(stream_id);
    viewer.statistics_at.reset();
    if (retry) {
        // The negotiated track and audio subscription are still live.
        send(std::move(command));
        viewer.failed = false;
        pause(viewer);
        return {{std::move(reply)}, {}, 1, {}, stream_id};
    }
    viewer.codec = codec->codec();
    auto feed = media.attach(1, true);
    send(std::move(command));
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
    if (viewer.failed)
        return;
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
            pb::ControlMessage reply;
            auto offer = reply.mutable_display_offer();
            offer->add_modes(pb::DISPLAY_MODE_HOST_DISPLAYS);
            offer->set_virtual_display_absence(pb::VIRTUAL_DISPLAY_ABSENCE_TURNED_OFF);
            std::lock_guard lock(inventory_lock);
            *offer->mutable_monitors() = inventory.monitors();
            return {{std::move(reply)}, {}};
        }
        if (streaming == id) {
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
        send(std::move(release));
    }
}
void Sessions::input(ConnectionId id, std::span<const Input> records) {
    if (streaming != id)
        return;
    pb::AgentCommand command;
    auto buffer = command.mutable_input()->mutable_records();
    for (auto &record : records) {
        auto bytes = record.encode();
        buffer->append(reinterpret_cast<const char *>(bytes.data()), bytes.size());
    }
    send(std::move(command));
}
void Sessions::stream_started(ConnectionId, const pb::StreamStarted &started) {
    log::write(log::Level::Info, "screen started with " + started.encoder_name());
}
void Sessions::stream_failed(ConnectionId id, const pb::AgentError &error) {
    if (streaming != id || error.display() != 0)
        return;
    auto &viewer = viewers.at(id);
    log::write(log::Level::Error, error.message());
    viewer.failed = true;
    viewer.network_paused = false;
    // The client may have lost its picture before it could send any ups.
    pb::AgentCommand release;
    release.set_release_all_input(true);
    send(std::move(release));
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
        commands->enqueue(std::move(stop));
        commands->enqueue(std::move(reset));
        log::write(log::Level::Info, "screen session ended");
    }
}
} // namespace arc::host
