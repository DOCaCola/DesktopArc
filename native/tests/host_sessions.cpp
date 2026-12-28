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
    unsigned attention = 0;
    sessions.attention = [&] { ++attention; };
    pb::ControlMessage special;
    special.mutable_secure_attention();
    sessions.dispatch(1, special);
    check(attention == 1, "service secure attention callback");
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
    const auto &mid = initial.messages.at(0).display_status().displays(0).mid();
    check(!mid.empty(), "initial video track");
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
    check(layout.displays(0).width_px() == 1280 && layout.displays(0).mid() == mid,
          "resume at new native size on the existing track");
    pb::StreamStarted changed;
    changed.set_width_px(1600);
    changed.set_height_px(900);
    changed.set_refresh_mhz(120000);
    changed.set_encoder_name("new encoder");
    auto current = sessions.stream_started(1, changed).value();
    check(current.displays(0).mid() == mid && current.displays(0).width_px() == 1600 &&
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
void displays() {
    Sessions sessions;
    SignedIn viewer{};
    auto codec = viewer.client_hello.add_codecs();
    codec->set_codec(pb::CODEC_H264);
    codec->set_chroma(pb::CHROMA_FORMAT_420);
    codec->set_bit_depth(8);
    codec->set_max_width(1920);
    auto alternative = viewer.client_hello.add_codecs();
    *alternative = *codec;
    alternative->set_codec(pb::CODEC_AV1);
    sessions.action(1, viewer);
    sessions.action(2, viewer);
    pb::AgentReady agent;
    *agent.add_encoders() = *codec;
    auto monitor = [&](const char *name, int width = 1920) {
        auto slot = agent.monitors_size();
        auto screen = agent.add_monitors();
        screen->set_index(slot);
        screen->set_primary(!slot);
        screen->set_device_name(name);
        screen->set_width_px(width);
        screen->set_height_px(1080);
    };
    monitor("first");
    monitor("second");
    monitor("large", 3840);
    auto queue = std::make_shared<AgentCommandQueue>();
    auto request = [](std::initializer_list<uint32_t> indexes) {
        pb::ControlMessage message;
        auto body = message.mutable_display_request();
        body->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        for (auto index : indexes)
            body->add_host_monitor_indexes(index);
        return message;
    };
    pb::ControlMessage settings;
    settings.mutable_stream_settings()->set_bandwidth_mode(pb::BANDWIDTH_MODE_FIXED);
    settings.mutable_stream_settings()->set_bandwidth_kbps(8000);
    auto offline = sessions.dispatch(1, settings).messages.at(0).error();
    check(offline.code() == pb::ERROR_CODE_AGENT_UNAVAILABLE && offline.displays().empty(), "unscoped agent loss");
    sessions.console_changed(queue, agent);
    check(sessions.resume(1).messages.at(0).has_display_offer(), "initial offer");
    auto oversized = sessions.dispatch(1, request({0, 1, 2, 3, 4})).messages.at(0).error();
    check(std::ranges::equal(oversized.displays(), std::array{0u, 1u, 2u, 3u, 4u}), "all slots of refused request");
    auto refused = sessions.dispatch(1, request({5, 6})).messages.at(0).error();
    check(std::ranges::equal(refused.displays(), std::array{0u, 1u}), "all missing");
    auto format = sessions.dispatch(1, request({2})).messages.at(0).error();
    check(format.code() == pb::ERROR_CODE_ENCODER_FAILED && format.displays_size() == 1 &&
          format.displays(0) == 0, "codec failure names the request slot");
    sessions.console_changed(queue, agent);
    check(sessions.resume(1).messages.at(0).has_display_offer(), "fresh offer without a layout");
    auto selection = sessions.dispatch(1, request({99, 1, 2, 0}));
    check(selection.media && selection.media->video == 10 && selection.input_displays == 10 &&
          selection.messages.size() == 3, "sparse subscription");
    auto &missing = selection.messages[0].error();
    auto &unsupported = selection.messages[1].error();
    auto &layout = selection.messages[2].display_status();
    check(missing.displays_size() == 1 && missing.displays(0) == 0 &&
          unsupported.displays_size() == 1 && unsupported.displays(0) == 2 &&
          unsupported.code() == pb::ERROR_CODE_ENCODER_FAILED, "separate failure reasons");
    check(layout.displays_size() == 2 && layout.displays(0).display() == 1 && layout.displays(1).display() == 3 &&
          layout.displays(0).mid() != layout.displays(1).mid(), "original display numbers and unique tracks");
    auto join = sessions.dispatch(2, request({0, 1}));
    check(join.media && join.stream_id == selection.stream_id && join.input_displays == 10 &&
          join.messages.at(0).display_status().SerializeAsString() == layout.SerializeAsString(),
          "a participant receives the existing sparse layout");
    sessions.release(2);
    pb::EncoderStatistics stats;
    stats.set_display(1);
    check(sessions.statistics(1, stats, arc::Clock::now())->target_kbps() == 4000, "shared connection limit");
    sessions.console_changed({}, {});
    agent.clear_monitors();
    monitor("inserted");
    monitor("first");
    monitor("second");
    auto replacement = std::make_shared<AgentCommandQueue>();
    sessions.console_changed(replacement, agent);
    auto restored = sessions.resume(1);
    auto &resumed = restored.messages.at(0).display_status();
    check(!restored.media && restored.input_displays == 10 && resumed.displays_size() == 2 &&
          resumed.displays(0).monitor_index() == 2 && resumed.displays(1).monitor_index() == 1 &&
          resumed.displays(0).mid() == layout.displays(0).mid(), "restore by name after reordering");

    // WM_DISPLAYCHANGE precedes the removal timeout. No event follows it.
    agent.mutable_monitors()->RemoveLast();
    sessions.console_changed(replacement, agent);
    auto current = sessions.resume(1);
    check(current.messages.empty(), "hold complete layout during temporary monitor loss");
    monitor("second");
    sessions.console_changed(replacement, agent);
    check(sessions.resume(1).messages.at(0).display_status().displays_size() == 2, "temporary loss restored");
    agent.mutable_monitors()->RemoveLast();
    sessions.console_changed(replacement, agent);
    check(sessions.resume(1).messages.empty(), "wait for capture timeout");
    pb::AgentError lost;
    lost.set_code(pb::ERROR_CODE_DISPLAY_UNAVAILABLE);
    lost.set_display(1);
    auto remaining = sessions.stream_failed(1, lost);
    const auto &single = remaining.messages.at(0).display_status();
    check(single.displays_size() == 1 && single.displays(0).display() == 3 && !single.notice().empty() &&
          !remaining.stream_id && !remaining.media, "survivor continues without restart");
    check(sessions.resume(1).messages.at(0).display_status().notice().empty(), "notice only once");
    check(!sessions.statistics(1, stats, arc::Clock::now()), "retired statistics");
    stats.set_display(3);
    check(sessions.statistics(1, stats, arc::Clock::now())->target_kbps() == 8000, "survivor gets full budget");
    agent.mutable_monitors()->RemoveLast();
    sessions.console_changed(replacement, agent);
    sessions.resume(1);
    lost.set_display(3);
    auto fallback = sessions.stream_failed(1, lost);
    const auto &primary = fallback.messages.at(0).display_status();
    check(!fallback.media && fallback.stream_id > restored.stream_id && fallback.input_displays == 8 &&
          primary.displays(0).monitor_index() == 0 && primary.displays(0).mid() == single.displays(0).mid() &&
          !primary.notice().empty(), "continue immediately on primary with the same track");
    agent.clear_monitors();
    monitor("another");
    *agent.mutable_encoders(0) = *alternative;
    sessions.console_changed(replacement, agent);
    sessions.resume(1);
    auto change = sessions.stream_failed(1, lost);
    check(change.reselect.has_value(), "new format needs renegotiation");
    auto switched = sessions.reselect(1);
    auto &new_track = switched.messages.at(0).display_status().displays(0);
    check(switched.media && switched.input_displays == 8 && new_track.codec() == pb::CODEC_AV1 &&
          new_track.mid() != single.displays(0).mid(), "new primary uses a compatible codec");
    monitor("choice");
    sessions.console_changed(replacement, agent);
    sessions.stream_failed(1, lost);
    auto choice = sessions.dispatch(1, request({1}));
    auto &chosen = choice.messages.at(0).display_status().displays(0);
    check(chosen.display() == 0 && chosen.monitor_index() == 1, "explicit choice overrides interrupted layout");
    check(sessions.reselect(1).messages.empty(), "late automatic reselect ignored");
    auto other = sessions.dispatch(1, request({0}));
    auto &zero = other.messages.at(0).display_status().displays(0);
    check(!other.media && zero.mid() == chosen.mid() && zero.monitor_index() == 0, "change monitor on same MID");
    auto both = sessions.dispatch(1, request({0, 1}));
    auto &pair = both.messages.at(0).display_status();
    check(both.media && pair.displays_size() == 2 && pair.displays(0).mid() == zero.mid(), "add only new track");
    auto invalid = sessions.dispatch(1, request({9}));
    check(invalid.messages.size() == 2 && invalid.messages[0].has_error() &&
          invalid.messages[1].display_status().SerializeAsString() == pair.SerializeAsString() &&
          !invalid.stream_id && !invalid.media, "refusal leaves active layout intact");
    auto reduced = sessions.dispatch(1, request({1}));
    auto again = sessions.dispatch(1, request({0, 1}));
    check(!reduced.media && !again.media && again.messages.at(0).display_status().displays(1).mid() ==
          pair.displays(1).mid(), "reactivate idle negotiated track without new offer");
    sessions.sound_rate(256);
    settings.mutable_stream_settings()->set_audio_enabled(true);
    settings.mutable_stream_settings()->set_bandwidth_kbps(100);
    sessions.dispatch(1, settings);
    stats.set_display(0);
    auto target = [&] { return sessions.statistics(1, stats, arc::Clock::now())->target_kbps(); };
    check(target() == 372, "fixed minimum less stereo high quality, divided over two tracks");
    settings.mutable_stream_settings()->set_bandwidth_mode(pb::BANDWIDTH_MODE_AUTOMATIC);
    sessions.dispatch(1, settings);
    ipc::VideoFeedback feedback;
    feedback.set_bitrate_kbps(100000);
    feedback.set_reserve(.1);
    both.feedback(feedback);
    check(target() == (50000 - 256) / 2, "automatic ceiling less sound");
    feedback.set_bitrate_kbps(10000);
    feedback.set_reserve(.12);
    both.feedback(feedback);
    check(target() == (8800 - 256) / 2, "standing queue reserve before sound");
    replacement->close();
    std::vector<pb::AgentCommand> commands;
    replacement->forward([&](auto frame) { commands.push_back(arc::unframe<pb::AgentCommand>(frame)); });
    const auto &start = commands.at(0).start_stream();
    check(start.targets_size() == 2 && start.targets(0).display() == 1 &&
          start.targets(0).device_name() == "second" && start.targets(1).device_name() == "first" &&
          start.encoder().bitrate_kbps() == 4000, "restored capture targets");
}
int main() try {
    displays();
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
    check(sessions.dispatch(2, request).messages.empty(), "wait for the lead to retry");
    auto retry = sessions.dispatch(1, request);
    check(!retry.media && retry.messages.at(0).has_display_status() && retry.input_displays.test(0),
          "retry on existing negotiated track");
    publish(Kind::Video, 0);
    check(sessions.statistics(1, sample, now + 2s).value().actual_kbps() == 0, "fresh retry boundary");
    check(first.stream_id && retry.stream_id > first.stream_id, "retry has a new stream identity");
    check(sessions.layout_updates.contains(2), "second client must negotiate on its own connection");
    auto successor = sessions.reselect(2);
    check(successor.media && successor.stream_id == retry.stream_id, "joined without restarting capture");
    sessions.release(1);
    check(sessions.resume(2).messages.at(0).has_display_status(), "lead handoff retained the current picture");
    sessions.release(2);
    queue->close();
    std::vector<pb::AgentCommand> commands;
    queue->forward([&](auto frame) { commands.push_back(arc::unframe<pb::AgentCommand>(frame)); });
    check(commands.size() > 5 && commands[3].has_input(), "keyboard after encoder failure");
    const auto &bytes = commands[3].input().records();
    auto batch = arc::InputBatch::decode({reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()});
    check(std::ranges::equal(batch.records(), keys), "forward all keyboard records without a picture");
    check(std::ranges::count_if(commands, &pb::AgentCommand::has_start_stream) == 2 &&
          commands[0].start_stream().stream_id() == first.stream_id &&
          commands[4].start_stream().stream_id() == retry.stream_id, "one capture across participant changes");
    check(commands[1].release_all_input() && commands[2].stop_stream() &&
          std::ranges::count_if(commands, &pb::AgentCommand::has_stop_stream) == 2 &&
          commands.at(commands.size() - 2).stop_stream() && commands.back().reset_input(),
          "stop on failure and last viewer departure");
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
