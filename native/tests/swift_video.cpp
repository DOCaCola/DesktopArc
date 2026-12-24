// SPDX-License-Identifier: MPL-2.0
#include "swift_video.h"
#include "session_fixture.hpp"
#include "nearby_bridge.hpp"
#include "media.hpp"
#include "temp.hpp"
#include <iostream>

bool exercise_video(const char *directory, ArcVideoCallback callback, void *context) try {
    VideoSamples samples;
    unsigned index = 0;
    for (auto name : {"frame.h264", "frame.hevc", "frame.av1"}) {
        auto bytes = arc::test::read(std::filesystem::path(directory) / name);
        auto p = reinterpret_cast<const std::byte *>(bytes.data());
        samples.frames[index++].assign(p, p + bytes.size());
    }
    exercise_session("", &samples);
    rtc::Cleanup().get();
    arc::client::Media session(2);
    arc_client_set_video_sink(session.id(), callback, context);
    for (unsigned i = 0; i < samples.frames.size(); i++) {
        auto &frame = samples.frames[i];
        if (!session.video(i, i + 1, true, 100000,
                           {reinterpret_cast<const uint8_t *>(frame.data()), frame.size()}))
            return false;
    }
    arc_client_set_video_sink(session.id(), nullptr, nullptr);
    return true;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return false;
}

ArcNearby *nearby_fixture(bool changed) {
    using namespace arc::discovery;
    return new ArcNearby(
        [changed](std::stop_token) {
            Host desk{"Desk 10",
                      "desk.local",
                      40400,
                      {"192.0.2.2", "2001:db8::1"},
                      {"00:1a:2b:3c:4d:ef"},
                      "device",
                      OS::Windows,
                      arc::protocol_major + 1};
            if (changed) {
                desk.instance = "DESK 10";
                desk.port = 40401;
                return std::vector<Host>{desk};
            }
            Host second{"Desk 2", "second.local", 40400, {}, {}, {}, {}, {}};
            return std::vector<Host>{desk, second};
        },
        std::chrono::seconds(5));
}
