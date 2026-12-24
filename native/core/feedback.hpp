// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "rtp.hpp"
#include "screen.hpp"
namespace arc::rtp {
class ArrivalLog {
    std::map<int64_t, int64_t> arrivals;
    std::optional<int64_t> highest;
    // Keep recent receipts so a missing packet arriving after its report
    // can be acknowledged without counting packets twice.
    std::map<int64_t, int64_t> reported;
    uint8_t count = 0;

  public:
    void add(uint16_t id, Time time);
    size_t size() const { return arrivals.size(); }
    binary report(uint32_t source);
};
struct Sample {
    uint16_t sequence;
    std::optional<int64_t> received_ticks;
};
std::vector<Sample> decode_twcc(Bytes packet);
struct Record {
    uint64_t id;
    Time sent;
    size_t size;
    bool acked = false, missing = false;
};
class Feedback {
    std::deque<Record> history;
    uint64_t serial = 0;
    Screen screen;
    Time epoch;
    std::optional<int64_t> newest;
    double ms(Time now) const { return std::chrono::duration<double, std::milli>(now - epoch).count(); }

  public:
    explicit Feedback(Time start = Clock::now()) : epoch(start) {}
    unsigned kbps = 5000;
    std::optional<double> loss;
    void round_trip(std::chrono::milliseconds rtt, Time now);
    // The highest rate that video can use, in bits per second.
    void desired(double bps);
    RateCuts cuts() const { return screen.cuts(); }
    RateSample sample(Time now) const { return screen.sample(ms(now)); }
    Pace pacing() const { return screen.pacing(); }
    VideoProgress progress() const { return screen.progress(); }
    uint16_t next_sequence() const { return uint16_t(serial); }
    void sent(Time time, size_t size);
    void update(Bytes packet, Time now);
};
} // namespace arc::rtp
