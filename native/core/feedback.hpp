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
    // The first packet that no report covers yet, and when a report last
    // covered new ones.
    uint64_t uncovered = 0;
    Time progress_at;
    double ms(Time now) const { return std::chrono::duration<double, std::milli>(now - epoch).count(); }

  public:
    explicit Feedback(Time start = Clock::now()) : epoch(start), progress_at(start) {}
    unsigned kbps = 5000;
    std::optional<double> loss;
    void round_trip(std::chrono::milliseconds rtt, Time now);
    // The highest rate that video can use, in bits per second.
    void desired(double bps);
    RateCuts cuts() const { return screen.cuts(); }
    RateSample sample(Time now) const { return screen.sample(ms(now)); }
    Pace pacing() const { return screen.pacing(); }
    VideoProgress progress() const { return screen.progress(); }
    // The part of the estimate that video leaves free. It grows from 10 to 12%
    // with a queue that stays on the path, so that the queue can drain.
    double reserve() const { return .1 + .02 * std::clamp((screen.standing_queue() - 5) / 10, 0., 1.); }
    // How long packets waited on the path at the last report.
    Clock::duration queueing() const;
    uint16_t next_sequence() const { return uint16_t(serial); }
    // From when the reports count as overdue, unless another one comes first.
    // They cover a packet within a round trip and the interval between them. A
    // full queue adds to that, so a packet gets half a second. As long as
    // reports still cover new packets, the path only is slow.
    Time overdue() const;
    // Returns the number of this packet, which fate takes.
    uint64_t sent(Time time, size_t size);
    // What the reports say about a packet. Unknown until one covers it.
    enum class Fate { Unknown, Arrived, Lost };
    Fate fate(uint64_t id) const;
    void update(Bytes packet, Time now);
};
} // namespace arc::rtp
