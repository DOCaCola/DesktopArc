// SPDX-License-Identifier: MPL-2.0
#include "sessions.hpp"
#include <iostream>

using namespace arc::host;

void check(bool result, const char *why) {
    if (!result)
        throw std::runtime_error(why);
}

void recovery() {
    Sessions sessions;
    SignedIn viewer{};
    auto codec = viewer.client_hello.add_codecs();
    codec->set_codec(pb::CODEC_H264);
    codec->set_chroma(pb::CHROMA_FORMAT_420);
    codec->set_bit_depth(8);
    sessions.action(1, viewer);
    pb::ControlMessage settings, request, paused;
    settings.mutable_stream_settings()->set_frame_rate_limit(60);
    request.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    check(sessions.dispatch(1, settings).messages.at(0).error().code() == pb::ERROR_CODE_AGENT_UNAVAILABLE,
          "no agent");
    pb::AgentReady agent;
    auto first = std::make_shared<AgentCommandQueue>();
    sessions.console_changed(first, agent);
    check(sessions.resume(1).messages.at(0).error().code() == pb::ERROR_CODE_DISPLAY_UNAVAILABLE,
          "no monitor");
    auto display = agent.add_monitors();
    display->set_primary(true);
    display->set_width_px(1920);
    display->set_height_px(1080);
    sessions.console_changed(first, agent);
    check(sessions.resume(1).messages.at(0).error().code() == pb::ERROR_CODE_ENCODER_FAILED, "no encoder");
    *agent.add_encoders() = *codec;
    sessions.console_changed(first, agent);
    check(sessions.resume(1).messages.at(0).has_display_offer(), "offer when available");
    auto initial = sessions.dispatch(1, request);
    ipc::VideoFeedback feedback;
    feedback.set_bitrate_kbps(2700);
    initial.feedback(feedback);
    sessions.console_changed({}, {});
    check(sessions.resume(1).messages.at(0).error().code() == pb::ERROR_CODE_AGENT_UNAVAILABLE, "loss");
    const arc::Input ignored[]{{arc::Input::KeyDown, 0, 4}};
    sessions.input(1, ignored);
    paused.mutable_video_pause()->set_paused(true);
    sessions.dispatch(1, paused);
    settings.mutable_stream_settings()->set_frame_rate_limit(30);
    sessions.dispatch(1, settings);
    auto next = std::make_shared<AgentCommandQueue>();
    sessions.console_changed(next, {});
    check(sessions.resume(1).messages.at(0).error().code() == pb::ERROR_CODE_DISPLAY_UNAVAILABLE,
          "replacement has no monitor");
    const arc::Input wake[]{{arc::Input::KeyDown, 0, 4}, {arc::Input::KeyUp, 0, 4}};
    sessions.input(1, wake);
    display->set_width_px(1280);
    agent.mutable_encoders(0)->set_codec(pb::CODEC_AV1);
    sessions.console_changed(next, agent);
    check(sessions.resume(1).messages.at(0).has_error(), "no reuse of incompatible codec");
    *agent.add_encoders() = *codec;
    sessions.console_changed(next, agent);
    auto resumed = sessions.resume(1);
    check(!resumed.media && resumed.stream_id > initial.stream_id, "reuse existing track");
    const auto &layout = resumed.messages.at(0).display_status();
    check(layout.displays(0).width_px() == 1280 && layout.displays(0).mid() == "screen",
          "resume at new native size on the existing track");
    pb::StreamStarted changed;
    changed.set_width_px(1600);
    changed.set_height_px(900);
    changed.set_refresh_mhz(120000);
    changed.set_encoder_name("new encoder");
    auto current = sessions.stream_started(1, changed).value();
    check(current.displays(0).mid() == "screen" && current.displays(0).width_px() == 1600 &&
          current.displays(0).height_px() == 900 && current.displays(0).refresh_mhz() == 120000 &&
          current.displays(0).encoder_name() == "new encoder", "mode change on running stream");
    agent.add_monitors()->set_index(1);
    sessions.console_changed(next, agent);
    auto updated = sessions.resume(1);
    check(updated.messages.at(0).display_status().monitors_size() == 2 &&
          updated.messages.at(0).display_status().displays(0).width_px() == 1600 && !updated.media,
          "monitor arrival keeps active display");
    next->close();
    std::vector<pb::AgentCommand> commands;
    next->forward([&](auto frame) { commands.push_back(arc::unframe<pb::AgentCommand>(frame)); });
    check(commands.size() == 3 && commands[0].has_input(), "keyboard on a headless replacement");
    const auto &bytes = commands[0].input().records();
    auto batch = arc::InputBatch::decode({reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()});
    check(std::ranges::equal(batch.records(), wake), "wake keys reach the live agent");
    check(commands[1].start_stream().encoder().bitrate_kbps() == 2700 &&
              commands[1].start_stream().encoder().frame_rate_limit() == 30 &&
              commands[1].start_stream().targets(0).width_px() == 1280 &&
              commands[2].pause_capture().paused(), "restore estimate and latest settings");
}
int main() try {
    recovery();
    auto queue = std::make_shared<AgentCommandQueue>();
    pb::AgentReady agent;
    auto monitor = agent.add_monitors();
    monitor->set_width_px(1920);
    monitor->set_height_px(1080);
    monitor->set_primary(true);
    auto codec = agent.add_encoders();
    codec->set_codec(pb::CODEC_AV1);
    codec->set_chroma(pb::CHROMA_FORMAT_420);
    codec->set_bit_depth(8);
    Sessions sessions;
    sessions.console_changed(queue, agent);
    SignedIn viewer{};
    *viewer.client_hello.add_codecs() = *codec;
    sessions.action(1, viewer);
    sessions.action(2, viewer);
    pb::ControlMessage request;
    request.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    auto first = sessions.dispatch(1, request);
    check(first.media && first.messages.at(0).has_display_status(), "initial offer");
    ipc::VideoFeedback feedback;
    feedback.set_bitrate_kbps(4500);
    feedback.set_round_trip_us(12000);
    feedback.set_loss_fraction(.125f);
    first.feedback(feedback);
    pb::EncoderStatistics sample;
    sample.set_encoder_name("AV1");
    sample.set_frames(100);
    sample.set_encode_p50_us(701);
    sample.set_encode_p95_us(1100);
    const auto now = arc::Clock::now();
    using namespace std::chrono_literals;
    using arc::ipc::Kind;
    auto publish = [&](Kind kind, uint8_t display) {
        sessions.media.publish({kind, display, false, 1, 0, 0, 0, std::vector<uint8_t>(5000)});
    };
    publish(Kind::Video, 0);
    check(sessions.statistics(1, sample, now).value().actual_kbps() == 0, "no startup rate");
    publish(Kind::Video, 0);
    publish(Kind::Video, 1);
    publish(Kind::Audio, 0);
    check(!sessions.statistics(2, sample, now + 250ms), "unsubscribed viewer");
    auto stats = sessions.statistics(1, sample, now + 500ms).value();
    check(stats.actual_kbps() == 80 && stats.target_kbps() == 4500 && stats.estimate_kbps() == 4500 &&
              stats.round_trip_us() == 12000 && stats.loss_fraction() == .125f &&
              stats.encoder_name() == "AV1" && stats.frame_rate() == 100 &&
              stats.encode_p50_us() == 701 && stats.encode_p95_us() == 1100, "per-display statistics");
    sessions.stream_failed(1, {});
    const arc::Input keys[]{{arc::Input::KeyDown, 0, 4}, {arc::Input::KeyUp, 0, 4},
                            {arc::Input::Text, 0, 0, 'a'}, {arc::Input::ReleaseAll}};
    sessions.input(1, keys);
    check(!sessions.statistics(1, sample, now + 1s), "late report after failure");
    first.feedback({});
    check(sessions.dispatch(2, request).messages.at(0).has_error(), "no stream takeover");
    auto retry = sessions.dispatch(1, request);
    check(!retry.media && retry.messages.at(0).has_display_status() && retry.input_displays.test(0),
          "retry on existing negotiated track");
    publish(Kind::Video, 0);
    check(sessions.statistics(1, sample, now + 2s).value().actual_kbps() == 0, "fresh retry boundary");
    check(first.stream_id && retry.stream_id > first.stream_id, "retry has a new stream identity");
    sessions.release(1);
    auto successor = sessions.dispatch(2, request);
    check(successor.media && successor.stream_id > retry.stream_id, "successor has a new stream identity");
    sessions.release(2);
    queue->close();
    std::vector<pb::AgentCommand> commands;
    queue->forward([&](auto frame) { commands.push_back(arc::unframe<pb::AgentCommand>(frame)); });
    check(commands.size() == 11 && commands[3].has_input(), "keyboard after encoder failure");
    const auto &bytes = commands[3].input().records();
    auto batch = arc::InputBatch::decode({reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()});
    check(std::ranges::equal(batch.records(), keys), "forward all keyboard records without a picture");
    commands.erase(commands.begin() + 3);
    check(commands[0].start_stream().stream_id() == first.stream_id &&
              commands[3].start_stream().stream_id() == retry.stream_id &&
              commands[7].start_stream().stream_id() == successor.stream_id, "start identifiers on agent pipe");
    check(commands[0].has_start_stream() && commands[1].release_all_input() &&
              commands[2].stop_stream() && commands[3].has_start_stream() && commands[4].has_pause_capture() &&
              commands[5].stop_stream() && commands[6].reset_input() && commands[7].has_start_stream() &&
              commands[8].stop_stream() && commands[9].reset_input(), "release before stopping a failed stream");
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
