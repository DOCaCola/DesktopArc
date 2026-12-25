// SPDX-License-Identifier: MPL-2.0
#include "frame_trace.hpp"
#include "sender_timing.hpp"
#include <stdexcept>

namespace {
using namespace arc;
using namespace arc::sim;
void check(bool valid) {
    if (!valid)
        throw std::runtime_error("frame log contract");
}

void exercise(bool live) {
    std::ostringstream log;
    FrameTrace trace(live, log);
    auto now = Clock::now();
    trace.queued(0, 1, 1000000, {true, 123}, 27, 5400, now - 1ms, now, 3000, {100, 25, 3, 70, 10});
    trace.sending(3000, now - 1ms, now);
    trace.sending(3000, now + 2s, now + 2s);
    trace.sent(3000, now + 3ms);
    trace.queued(1, 1, 1010000, {false, 70}, 0, 5400, now + 9ms, now + 10ms, 6000, {});
    // A keyframe replaces the second picture after its first packet.
    trace.sending(6000, now + 10ms, now + 11ms);
    trace.queued(2, 1, 1020000, {true, 90}, 0, 5400, now + 19ms, now + 20ms, 9000, {});
    trace.sending(9000, now + 20ms, now + 21ms);
    trace.sent(9000, now + 22ms);
    trace.repair(3000, 65535, now + 20ms);
    trace.repair(3000, 65535, now + 55ms);
    trace.cut(true, {400, 310, 1200, 900, 600, 800, 10});
    trace.cut(false, {421, 310, 1200, 900, 600, 800, 22, {14, 12, true, false, false}});
    trace.received(0, 1, 1000000, 1009000, 123, false, true);
    trace.loss();
    check(log.str().empty() == !live);
    trace.flush();
    const auto text = log.str();
    check(text.starts_with("pacer_backlog,0,27,5400\nframe_tx,0,1,1000000,123,1\n"));
    check(text.find("repair_totals,0,100,25,3,70,10\n") != text.npos);
    check(text.find("frame_rx,0,1,1000000,1009000,0,123,0,1\n") != text.npos);
    check(text.find("delay_trigger,421,14,12,1,0,0\n") != text.npos);
    check(text.find("frame_path,0,1000000,1001000,1001000,1001000,1004000\n") != text.npos);
    check(text.find("frame_path,2,1020000,1021000,1021000,1022000,1023000\n") != text.npos);
    check((text.find("frame_path,1,1010000,1011000,1011000,1012000,0\n") != text.npos) == !live);
    check(text.find("frame_path,0,") == text.rfind("frame_path,0,"));
    check(text.find("repair_tx,0,65535,1021000\nrepair_tx,0,65535,1056000\n") != text.npos);
    check(text.find("rate_sample,400,310,1200,900,600,800,10\n") != text.npos);
}
void admission() {
    Encoder encoder(11);
    auto now = Clock::time_point{};
    bool paused = false;
    size_t calls = 0;
    auto full = [&](size_t bytes) {
        ++calls;
        check(bytes > 1120);
        return false;
    };
    check(!encoder.tick("idle", 0, 50000, now, paused, full));
    check(paused && encoder.key && calls == 1);
    paused = false;
    size_t admitted = 0;
    auto frame = encoder.tick("idle", 1, 50000, now + 17ms, paused, [&](size_t bytes) {
        admitted = bytes;
        return true;
    });
    check(frame && frame->key && !paused && !encoder.key);
    check(payload(*frame, 0, 0, 0).size() == admitted + 4);
}

void timing() {
    std::ostringstream stream;
    auto start = Clock::time_point{};
    SenderTiming timing(start);
    timing.waited("pacer", start, start + 800us, start + 300us, 500, true);
    timing.waited("pacer", start + 350us, start + 800us, start + 3ms, 500, false);
    timing.sending(start + 3020us, 30, 0);
    timing.sending(start + 3030us, 0, 40);
    timing.prepared(5, start + 3200us, start + 3300us, start + 3400us, start + 3600us);
    timing.waited("tick", start + 4ms, start + 5ms, start + 6ms, 0, false);
    timing.write(stream);
    check(stream.str() == "sender_wait,pacer,0,800,300,500,notify,3020\n"
                          "sender_wait,pacer,350,800,3000,500,timeout,3020\n"
                          "sender_wait,tick,4000,5000,6000,0,timeout,-1\n"
                          "pacer_credit,3020,30,0\n"
                          "pacer_credit,3030,0,40\n"
                          "prepare,5,3200,3300,3400,3600\n");
}
} // namespace

int main() {
    exercise(true);
    exercise(false);
    admission();
    timing();
}
