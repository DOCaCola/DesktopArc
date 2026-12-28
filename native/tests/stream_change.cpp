// SPDX-License-Identifier: MPL-2.0
// A display starts again on the same track. The client may only take
// positions for it once a picture of the new stream is shown.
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

struct Sink final : client::EncodedSink {
    // The numbers of the pictures that reached each decoder
    std::array<std::vector<unsigned>, 2> pictures;
    bool video(uint32_t slot, uint32_t, bool, uint64_t capture_us, std::span<const uint8_t>) override {
        pictures.at(slot).push_back(unsigned(capture_us / 100000));
        return true;
    }
    void loss(uint32_t) override {}
    bool receive(bool, std::span<const uint8_t>) override { return true; }
};

// Loses or delays video packets on their way to the client. Delayed ones
// arrive with the next packet of any kind after their release.
struct Path final : rtc::MediaHandler {
    enum Fate { Pass, Drop, Hold };
    std::mutex mutex;
    std::function<Fate(const rtp::Packet &)> rule;
    rtc::message_vector held;
    bool release = false;
    void incoming(rtc::message_vector &messages, const rtc::message_callback &) override {
        std::lock_guard lock(mutex);
        std::erase_if(messages, [&](const auto &message) {
            if (!rule || message->type == rtc::Message::Control)
                return false;
            auto packet = rtp::Packet::parse(*message);
            const auto fate = packet ? rule(*packet) : Pass;
            if (fate == Hold)
                held.push_back(message);
            return fate != Pass;
        });
        if (std::exchange(release, false)) {
            messages.insert(messages.end(), held.begin(), held.end());
            held.clear();
        }
    }
    void set(std::function<Fate(const rtp::Packet &)> next) {
        std::lock_guard lock(mutex);
        rule = std::move(next);
    }
    size_t waiting() {
        std::lock_guard lock(mutex);
        return held.size();
    }
    void deliver() {
        std::lock_guard lock(mutex);
        rule = {};
        release = true;
    }
};

struct Session {
    static rtc::Configuration settings() {
        rtc::Configuration config;
        config.bindAddress = "127.0.0.1";
        config.disableAutoNegotiation = true;
        config.pacedWritable = [] {};
        return config;
    }
    rtc::PeerConnection host{settings()}, peer{settings()};
    Sink sink;
    client::MediaTracks tracks{sink, peer, std::make_shared<SessionWake>()};
    direct::Video video{host};
    std::shared_ptr<Path> path = std::make_shared<Path>();
    pb::DisplayStatus layout;
    bool paused = false;

    explicit Session(unsigned displays) {
        layout.set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        layout.set_stream_id(1);
        for (unsigned number = 0; number < displays; ++number) {
            auto display = layout.add_displays();
            display->set_display(number);
            display->set_codec(pb::CODEC_H264);
            display->set_mid("screen-" + std::to_string(number));
        }
        peer.setMediaHandler(path);
        video.configure({});
        negotiate();
        until([&] { return video.open(); }, "video tracks");
        for (unsigned number = 0; number < displays; ++number)
            picture(number, 1);
        until([&] { return tracks.current().count() == displays; }, "first pictures");
    }
    void exchange(auto &from, auto &to, rtc::Description::Type type) {
        from.setLocalDescription(type);
        until([&] { return from.gatheringState() == rtc::PeerConnection::GatheringState::Complete; }, "ICE");
        to.setRemoteDescription(rtc::Description(std::string(from.localDescription().value()), type));
    }
    void negotiate() {
        video.update(host, layout, [] {});
        auto start = video.take_start();
        tracks.update(layout);
        exchange(host, peer, rtc::Description::Type::Offer);
        tracks.negotiate(peer.remoteDescription().value());
        exchange(peer, host, rtc::Description::Type::Answer);
        require(start.has_value(), "start missing");
        tracks.start(start->video_start());
    }
    void pump() {
        tracks.poll();
        video.feedback([&](uint8_t, bool, uint32_t, bool hold, auto, float, double) { paused = hold; });
        for (unsigned i = 0; i < 4; ++i)
            video.send(true);
    }
    void until(const auto &ready, const char *reason) {
        const auto limit = Clock::now() + 5s;
        while (!ready()) {
            require(Clock::now() < limit, reason);
            pump();
            std::this_thread::sleep_for(1ms);
        }
    }
    void wait(Clock::duration time) {
        const auto end = Clock::now() + time;
        until([&] { return Clock::now() >= end; }, "");
    }
    void picture(uint32_t display, unsigned number, size_t filler = 0, bool key = true) {
        publish(display, number, filler, key, layout.stream_id());
    }
    void publish(uint32_t display, unsigned number, size_t filler, bool key, uint64_t stream) {
        std::vector<uint8_t> data{0, 0, 0, 1, uint8_t(key ? 0x65 : 0x41), 0x81, 0x23};
        if (filler) {
            data.insert(data.end(), {0, 0, 0, 1, 12});
            data.resize(data.size() + filler, 0xff);
            data.push_back(0x80);
        }
        video.enqueue(display, data, number * 100000ull, key, stream);
    }
    bool received(unsigned number, uint32_t slot = 0) const {
        return std::ranges::count(sink.pictures[slot], number) > 0;
    }
    bool usable(uint32_t slot = 0) const { return tracks.current().test(slot); }
    uint16_t sent() const { return video.estimate().next_sequence(); }
    // The host starts every display again. The client learns it separately.
    pb::VideoStart restart() {
        layout.set_stream_id(layout.stream_id() + 1);
        require(video.show(layout), "layout without a new offer");
        auto start = video.take_start();
        require(start.has_value(), "start missing");
        return start->video_start();
    }
    void learn(const pb::VideoStart &start) {
        tracks.update(layout);
        require(tracks.current().none(), "old picture accepted for the new layout");
        tracks.start(start);
    }
};

// The path has room for a few packets of a large picture when the monitor
// changes. The rest must disappear without a trace.
void waiting() {
    Session session(1);
    session.picture(0, 2, 2000000);
    const auto first = session.sent();
    session.until([&] { return uint16_t(session.sent() - first) > 20; }, "large picture");
    const auto kbps = session.video.estimate().kbps;
    auto start = session.restart();
    const auto switched = session.sent();
    const auto time = Clock::now();
    // This record was read before the service changed the stream.
    session.publish(0, 3, 0, true, 1);
    session.learn(start);
    // The new monitor takes a moment until its first picture.
    session.wait(100ms);
    require(uint16_t(session.sent() - switched) < 10, "old picture went on after the change");
    session.picture(0, 4, 6000);
    session.until([&] { return session.received(4); }, "new picture");
    require(session.usable(), "new picture not accepted");
    require(!session.received(2) && !session.received(3), "old picture arrived");
    session.until([&] { return !session.paused; }, "capture stayed paused");
    require(Clock::now() - time < 500ms, "capture paused for packets that were never sent");
    const auto last = uint16_t(session.sent() - 1);
    session.wait(1s);
    require(!session.paused, "capture stalled after the change");
    require(session.video.estimate().fate(last) == rtp::Feedback::Fate::Arrived, "transport receipt missing");
    require(session.video.estimate().kbps >= 0.9 * kbps, "bandwidth estimate fell");
    require(!session.sink.feedback.snapshot().repair_requests.accepted, "repair of a packet that was never sent");
    require(!session.sink.feedback.snapshot().keyframe_requests.accepted, "keyframe request without a loss");
}

// Media and control messages take different ways.
void early() {
    Session session(1);
    auto start = session.restart();
    session.picture(0, 2);
    session.until([&] { return session.received(2); }, "new picture");
    session.learn(start);
    require(session.usable(), "picture before the layout not accepted");
}

// An old picture is complete and decodable but arrives last.
void late() {
    Session session(1);
    session.path->set([](auto &) { return Path::Hold; });
    session.picture(0, 2);
    session.until([&] { return session.path->waiting() > 0; }, "old picture");
    session.learn(session.restart());
    session.path->deliver();
    session.until([&] { return session.received(2); }, "delayed picture");
    require(!session.usable(), "delayed picture accepted");
    session.picture(0, 3);
    session.until([&] { return session.received(3); }, "new picture");
    require(session.usable(), "new picture not accepted");
}

// The repeated part of an old picture completes it after the change.
void repeated() {
    Session session(1);
    std::atomic_bool complete = false;
    session.path->set([&, count = 0, missing = uint16_t(0)](const rtp::Packet &packet) mutable {
        if (packet.pt == 120)
            return rtp::get16(packet.payload, 0) == missing ? Path::Hold : Path::Pass;
        if (packet.marker)
            complete = true;
        if (++count != 2)
            return Path::Pass;
        missing = packet.sequence;
        return Path::Drop;
    });
    session.picture(0, 2, 6000);
    session.until([&] { return complete && session.path->waiting() > 0; }, "repeated packet");
    session.learn(session.restart());
    session.path->deliver();
    session.until([&] { return session.received(2); }, "repaired picture");
    require(!session.usable(), "repaired old picture accepted");
    session.picture(0, 3);
    session.until([&] { return session.received(3); }, "new picture");
    require(session.usable(), "new picture not accepted");
}

// Positions wait exactly as long as the picture itself.
void lost() {
    Session session(1);
    auto start = session.restart();
    session.learn(start);
    auto first = uint16_t(start.tracks(0).first_sequence());
    session.path->set([first](const rtp::Packet &packet) {
        return packet.pt == 96 && packet.sequence == first ? Path::Drop : Path::Pass;
    });
    session.picture(0, 2, 6000);
    session.until([&] {
        require(session.usable() == session.received(2), "positions and picture differ");
        return session.usable();
    }, "repaired picture");
    require(session.sink.feedback.snapshot().repair_requests.accepted, "nothing was lost");
}

void displays() {
    Session session(2);
    session.learn(session.restart());
    session.picture(0, 2);
    session.until([&] { return session.received(2); }, "first display");
    session.wait(100ms);
    require(session.usable(0) && !session.usable(1), "displays not separate");
    session.picture(1, 3);
    session.until([&] { return session.received(3, 1); }, "second display");
    require(session.usable(0) && session.usable(1), "second display not accepted");
}

// The remaining display moves to the first decoder.
void moved() {
    Session session(2);
    session.path->set([](auto &) { return Path::Hold; });
    session.picture(1, 2);
    session.until([&] { return session.path->waiting() > 0; }, "old picture");
    session.learn(session.restart());
    session.layout.mutable_displays()->DeleteSubrange(0, 1);
    require(session.video.show(session.layout), "layout without a new offer");
    require(!session.video.take_start(), "start without a change");
    session.tracks.update(session.layout);
    session.path->deliver();
    session.until([&] { return session.received(2); }, "delayed picture");
    require(!session.usable(), "delayed picture accepted in the new slot");
    session.picture(1, 3);
    session.until([&] { return session.received(3); }, "new picture");
    require(session.usable(), "new picture not accepted");
}

void agent() {
    Session session(1);
    session.path->set([](auto &) { return Path::Hold; });
    session.picture(0, 2);
    session.until([&] { return session.path->waiting() > 0; }, "old picture");
    session.tracks.agent_stopped();
    require(!session.usable(), "picture accepted without an agent");
    session.path->deliver();
    session.until([&] { return session.received(2); }, "delayed picture");
    require(!session.usable(), "delayed picture accepted without an agent");
    session.learn(session.restart());
    session.wait(100ms);
    require(!session.usable(), "picture of the lost agent accepted");
    session.picture(0, 3);
    session.until([&] { return session.received(3); }, "new picture");
    require(session.usable(), "new picture not accepted");
}

void offer() {
    Session session(1);
    session.path->set([](auto &) { return Path::Hold; });
    session.picture(0, 2);
    session.until([&] { return session.path->waiting() > 0; }, "old picture");
    session.layout.set_stream_id(2);
    session.negotiate();
    session.path->deliver();
    session.until([&] { return session.received(2); }, "delayed picture");
    require(!session.usable(), "delayed picture accepted after the offer");
    session.picture(0, 3);
    session.until([&] { return session.received(3); }, "new picture");
    require(session.usable(), "new picture not accepted");
}

// A viewer joins a stream that runs already, so its first pictures depend on
// others that it never had.
void follower() {
    Session session(1);
    session.learn(session.restart());
    const auto before = session.sent();
    session.picture(0, 2, 0, false);
    session.picture(0, 3, 0, false);
    session.wait(100ms);
    require(session.sent() == before, "picture without its keyframe sent");
    require(!session.usable(), "positions without a picture");
    session.picture(0, 4);
    session.picture(0, 5, 0, false);
    session.until([&] { return session.received(5); }, "pictures after the keyframe");
    require(session.usable() && session.received(4), "new picture not accepted");
    require(!session.sink.feedback.snapshot().repair_requests.accepted, "repair of a packet that was never sent");
}
} // namespace

int main(int argc, char **argv) try {
    const std::map<std::string_view, void (*)()> cases{
        {"waiting", waiting},   {"early", early}, {"late", late},   {"repeated", repeated}, {"lost", lost},
        {"displays", displays}, {"moved", moved}, {"agent", agent}, {"offer", offer},       {"follower", follower},
    };
    require(argc == 2, "expected a case");
    cases.at(argv[1])();
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
