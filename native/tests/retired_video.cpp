// SPDX-License-Identifier: MPL-2.0
#include "../transport/video.hpp"
#include "media_tracks.hpp"
#include <iostream>
#include <thread>

namespace {
using namespace arc;
using namespace std::chrono_literals;
namespace pb = desktoparc::v1;

void require(bool ok, const char *reason) {
    if (!ok)
        throw std::runtime_error(reason);
}

void until(const auto &ready, const char *reason) {
    auto limit = Clock::now() + 5s;
    while (!ready()) {
        require(Clock::now() < limit, reason);
        std::this_thread::sleep_for(1ms);
    }
}

struct Sink final : client::EncodedSink {
    std::array<unsigned, 2> pictures{};
    bool video(uint32_t slot, uint32_t, bool, uint64_t, std::span<const uint8_t>) override {
        ++pictures.at(slot);
        return true;
    }
    void loss(uint32_t) override {}
    bool receive(bool, std::span<const uint8_t>) override { return true; }
};

void retire(bool queued) {
    rtc::Configuration config;
    config.bindAddress = "127.0.0.1";
    config.disableAutoNegotiation = true;
    config.pacedWritable = [] {};
    rtc::PeerConnection host(config), peer(config);
    Sink sink;
    auto wake = std::make_shared<SessionWake>();
    client::MediaTracks tracks(sink, peer, wake);
    pb::DisplayStatus layout;
    layout.set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    for (unsigned number : {0, 1}) {
        auto display = layout.add_displays();
        display->set_display(number);
        display->set_codec(pb::CODEC_H264);
        display->set_mid("screen-" + std::to_string(number));
    }
    direct::Video video(host);
    video.configure({});
    video.update(host, layout, [] {});
    tracks.update(layout);
    auto exchange = [](auto &from, auto &to, rtc::Description::Type type) {
        from.setLocalDescription(type);
        until([&] { return from.gatheringState() == rtc::PeerConnection::GatheringState::Complete; }, "ICE");
        to.setRemoteDescription(rtc::Description(std::string(from.localDescription().value()), type));
    };
    exchange(host, peer, rtc::Description::Type::Offer);
    tracks.negotiate(peer.remoteDescription().value());
    exchange(peer, host, rtc::Description::Type::Answer);
    until([&] { return video.open(); }, "video tracks");

    bool paused = false;
    auto pump = [&] {
        tracks.poll();
        video.feedback([&](uint8_t number, bool keyframe, uint32_t, bool hold, auto, float, double) {
            require(!keyframe || number != 1, "picture requested for retired display");
            paused = hold;
        });
        video.send(true);
    };
    const uint8_t picture[]{0, 0, 0, 1, 0x65, 0x81, 0x23};
    video.enqueue(0, picture, 100000, true, 0);
    video.enqueue(1, picture, 100000, true, 0);
    until([&] {
        pump();
        return sink.pictures[0] == 1 && sink.pictures[1] == 1 &&
               video.estimate().fate(1) == rtp::Feedback::Fate::Arrived;
    }, "both tracks active");

    // Selection and capture failure both leave the old MID negotiated.
    // Deliver the final packet on either side of the complete status.
    layout.mutable_displays()->RemoveLast();
    auto last = video.estimate().next_sequence();
    video.enqueue(1, picture, 200000, true, 0);
    if (queued) {
        wake->wait(Clock::now());
        until([&] {
            video.send(true);
            return video.estimate().next_sequence() != last;
        }, "last packet sent");
        require(wake->wait(Clock::now() + 2s), "packet queued before display selection");
    }
    tracks.update(layout);
    // Keep the remaining display still beyond the sender's feedback deadline.
    // Do not let a later packet on that display mask a missing report.
    auto end = Clock::now() + 1s;
    while (Clock::now() < end) {
        pump();
        std::this_thread::sleep_for(1ms);
    }
    require(!paused, "capture stalled after display retirement");
    require(video.estimate().fate(last) == rtp::Feedback::Fate::Arrived, "missing final transport receipt");
    video.enqueue(0, picture, 300000, true, 0);
    until([&] {
        pump();
        return sink.pictures[0] == 2;
    }, "remaining display did not update");
    require(sink.pictures[1] == 1, "retired video reached the decoder");
}
} // namespace

int main(int argc, char **argv) try {
    require(argc == 2, "expected retirement case");
    retire(std::string_view(argv[1]) == "selection");
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
