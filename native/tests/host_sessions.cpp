// SPDX-License-Identifier: MPL-2.0
#include "sessions.hpp"
#include <iostream>

using namespace arc::host;

void check(bool result, const char *why) {
    if (!result)
        throw std::runtime_error(why);
}

int main() try {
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
    Sessions sessions(queue, agent);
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
    check(commands.size() == 10 && commands[0].start_stream().stream_id() == first.stream_id &&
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
