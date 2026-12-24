// SPDX-License-Identifier: MPL-2.0
#include "session_wake.hpp"
#include "track_queue.hpp"
#include "video_receiver.hpp"
#include <thread>
#include <iostream>

namespace {
using namespace arc;
using namespace arc::rtp;
using client::TrackQueue;

void check(bool valid, const char *reason) {
    if (!valid)
        throw std::runtime_error(reason);
}

void notifications() {
    SessionWake wake;
    wake.notify();
    check(wake.wait(Time::max()), "pending notification");
    std::jthread signal([&] { wake.notify(); });
    check(wake.wait(Time::max()), "asynchronous notification");
    check(!wake.wait(Clock::now()), "deadline reported as a notification");
    wake.fail(std::make_exception_ptr(std::runtime_error("transport ended")));
    try {
        wake.wait(Time::max());
    } catch (const std::runtime_error &error) {
        check(std::string_view(error.what()) == "transport ended", "wrong session error");
        return;
    }
    throw std::runtime_error("lost session error");
}

void overflow() {
    Time start{};
    TrackQueue screen(true), audio(false);
    auto packet = [](uint16_t seq, bool marker, bool key) {
        binary p(14);
        p[0] = byte{0x80};
        p[1] = marker ? byte{0xe0} : byte{0x60};
        put16(p, 2, seq);
        put32(p, 4, seq * 90);
        put32(p, 8, 10);
        p[12] = key ? byte{0x65} : byte{0x41};
        return p;
    };
    for (unsigned n = 0; n < 4000; ++n)
        screen.push(start, packet(n, false, false));
    screen.push(start, packet(4000, false, true));
    auto lost = screen.take();
    check(lost.overruns == 1 && lost.packets.empty(), "discard the damaged access unit");
    screen.push(start, feedback(1, 206, 10, 12));
    screen.push(start, packet(4001, true, true));
    check(!screen.ready(), "do not decode a trailing fragment");
    screen.push(start, packet(4002, true, false));
    screen.push(start, packet(4003, true, true));
    auto batch = screen.take();
    check(batch.packets.size() == 2 && !batch.overruns, "complete frames after overflow");
    ArrivalLog arrivals;
    std::vector<uint32_t> shown;
    unsigned requests = 0;
    VideoReceiver receiver(
        {10, 96, {}}, VideoCodec::H264, 42, arrivals, start, [&](binary) { ++requests; },
        [&](Frame frame) { shown.push_back(frame.timestamp); });
    receiver.request_keyframe(start);
    auto retry = receiver.due();
    check(retry == start + 500ms, "keyframe retry due");
    for (auto &item : batch.packets)
        receiver.receive(Packet::parse(item.packet).value(), item.arrived);
    receiver.poll(start + 1ms);
    check(shown == std::vector<uint32_t>{4003 * 90} && requests == 1 && receiver.due() > retry,
          "new keyframe delivered before retry");
    for (unsigned n = 0; n < 256; ++n)
        audio.push(start, binary(32768));
    audio.push(start, binary(11));
    auto sound = audio.take();
    check(sound.overruns == 1 && sound.packets.size() == 1 && sound.packets.front().packet.size() == 11,
          "retain newest sound packet");
}
} // namespace

int main() try {
    notifications();
    overflow();
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
