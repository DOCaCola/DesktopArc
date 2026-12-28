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
    sessions.stream_failed(1, 0);
    first.feedback({});
    check(sessions.dispatch(2, request).messages.at(0).has_error(), "no stream takeover");
    auto retry = sessions.dispatch(1, request);
    check(!retry.media && retry.messages.at(0).has_display_status() && retry.input_displays.test(0),
          "retry on existing negotiated track");
    sessions.release(1);
    check(sessions.dispatch(2, request).media.has_value(), "next session can stream");
    sessions.release(2);
    queue->close();
    std::vector<pb::AgentCommand> commands;
    queue->forward([&](auto frame) { commands.push_back(arc::unframe<pb::AgentCommand>(frame)); });
    check(commands.size() == 9 && commands[0].has_start_stream() && commands[1].stop_stream() &&
              commands[2].has_start_stream() && commands[3].has_pause_capture() &&
              commands[4].stop_stream() && commands[5].reset_input() && commands[6].has_start_stream() &&
              commands[7].stop_stream() && commands[8].reset_input(), "stop, restart and release order");
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
