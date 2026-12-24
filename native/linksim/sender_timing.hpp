// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include <ostream>
#include <vector>

namespace arc::sim {
// Optional detailed measurements. Keep one monotonic origin for the entire
// scene. Waits can end early for feedback or span multiple capture ticks.
class SenderTiming {
    using Time = Clock::time_point;
    struct Wait {
        const char *reason;
        Time start, deadline, returned;
        size_t backlog;
        bool notified;
        Time next_send{};
    };
    struct Credit {
        Time release;
        double payload, discount;
    };
    struct Preparation {
        unsigned id;
        Time start, payload, packetized, queued;
    };
    Time origin;
    std::vector<Wait> waits;
    std::vector<Credit> credits;
    std::vector<Preparation> frames;
    size_t pending = 0;
    int64_t us(Time t) const {
        return std::chrono::duration_cast<std::chrono::microseconds>(t - origin).count();
    }

  public:
    explicit SenderTiming(Time start) : origin(start) {
        waits.reserve(16384);
        credits.reserve(16384);
        frames.reserve(3072);
    }
    void waited(const char *reason, Time start, Time deadline, Time returned, size_t backlog, bool notified) {
        waits.push_back({reason, start, deadline, returned, backlog, notified});
    }
    void sending(Time time, double payload, double discount) {
        while (pending < waits.size())
            waits[pending++].next_send = time;
        if (payload || discount)
            credits.push_back({time, payload, discount});
    }
    void prepared(unsigned id, Time start, Time payload, Time packetized, Time queued) {
        frames.push_back({id, start, payload, packetized, queued});
    }
    void write(std::ostream &out) const {
        for (auto &w : waits)
            out << "sender_wait," << w.reason << ',' << us(w.start) << ',' << us(w.deadline) << ','
                << us(w.returned) << ',' << w.backlog << ',' << (w.notified ? "notify" : "timeout") << ','
                << (w.next_send == Time{} ? -1 : us(w.next_send)) << '\n';
        for (auto &c : credits)
            out << "pacer_credit," << us(c.release) << ',' << c.payload << ',' << c.discount << '\n';
        for (auto &f : frames)
            out << "prepare," << f.id << ',' << us(f.start) << ',' << us(f.payload) << ','
                << us(f.packetized) << ',' << us(f.queued) << '\n';
    }
};
} // namespace arc::sim
