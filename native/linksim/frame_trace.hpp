// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "scene.hpp"
#include "repair_totals.hpp"
#include "screen.hpp"
#include <algorithm>
#include <iostream>
#include <sstream>
#include <variant>

namespace arc::sim {
// Keep the timing path free of stream formatting and filesystem writes.
// The controlled loss fixture terminates the peers mid-scene and needs
// the same records immediately to know when recovery has completed.
class FrameTrace {
    using Time = Clock::time_point;
    struct Sent {
        unsigned id, phase;
        int64_t stamp;
        size_t bytes, backlog;
        unsigned kbps;
        bool key;
        rtp::RepairTotals repairs;
        void write(std::ostream &out) const {
            out << "pacer_backlog," << id << ',' << backlog << ',' << kbps << '\n'
                << "frame_tx," << id << ',' << phase << ',' << stamp << ',' << bytes << ',' << key << '\n'
                << "repair_totals," << id << ',' << repairs.original << ',' << repairs.retransmitted << ','
                << repairs.discarded_packets << ',' << repairs.discarded_bytes << ',' << repairs.pending_bytes
                << '\n';
        }
    };
    struct Received {
        uint64_t id;
        unsigned phase;
        int64_t stamp, received, eligible;
        size_t bytes;
        bool shown, key;
        void write(std::ostream &out) const {
            out << "frame_rx," << id << ',' << phase << ',' << stamp << ',' << received << ',' << eligible
                << ',' << bytes << ',' << shown << ',' << key << '\n';
        }
    };
    struct Repair {
        unsigned id;
        uint16_t original;
        int64_t released;
        void write(std::ostream &out) const {
            out << "repair_tx," << id << ',' << original << ',' << released << '\n';
        }
    };
    struct Loss {
        int64_t time;
        void write(std::ostream &out) const { out << "frame_loss," << time << '\n'; }
    };
    struct Cut {
        bool loss;
        RateSample sample;
        void write(std::ostream &out) const {
            out << "screen content estimate cut for " << (loss ? "loss" : "delay") << '\n';
            out << "rate_sample," << sample.now << ',' << sample.idle_exit << ',' << sample.sent << ','
                << sample.acked << ',' << sample.fast << ',' << sample.delivered << ',' << sample.queue
                << '\n';
            if (!loss) {
                const auto &cut = sample.delay;
                out << "delay_trigger," << sample.now << ',' << cut.trend << ',' << cut.threshold << ','
                    << cut.trend_over << ',' << cut.high_queue << ',' << cut.severe << '\n';
            }
        }
    };
    struct Path {
        unsigned id;
        int64_t stamp;
        uint32_t timestamp;
        Time start, queued, due{}, first{}, last{};
        int64_t micros(Time t) const {
            return t == Time{}
                       ? int64_t{}
                       : stamp + std::chrono::duration_cast<std::chrono::microseconds>(t - start).count();
        }
        void write(std::ostream &out) const {
            out << "frame_path," << id << ',' << stamp << ',' << micros(queued) << ',' << micros(due) << ','
                << micros(first) << ',' << micros(last) << '\n';
        }
    };
    bool live;
    std::ostream &output;
    std::vector<std::variant<Sent, Received, Cut, Loss, Repair>> events;
    std::vector<Path> paths;
    size_t transmitting = 0;
    template <class Event> void append(Event event) {
        if (live)
            event.write(output);
        else
            events.emplace_back(event);
    }

  public:
    explicit FrameTrace(bool live, std::ostream &output = std::cerr) : live(live), output(output) {
        events.reserve(4096);
        paths.reserve(3072);
    }
    void queued(unsigned id, unsigned phase, int64_t stamp, Frame frame, size_t backlog, unsigned kbps,
                Time start, Time queued, uint32_t timestamp, rtp::RepairTotals repairs) {
        paths.push_back({id, stamp, timestamp, start, queued});
        append(Sent{id, phase, stamp, frame.bytes, backlog, kbps, frame.key, repairs});
    }
    // Original packets leave in frame order. Repairs are never counted
    // as the start or end of the original train.
    void sending(Time due, Time attempted = Clock::now()) {
        auto &path = paths.at(transmitting);
        if (path.first == Time{}) {
            path.due = std::max(path.queued, due);
            path.first = attempted;
        }
    }
    void sent(Time accepted = Clock::now()) {
        auto &path = paths.at(transmitting++);
        path.last = accepted;
        if (live)
            path.write(output);
    }
    // A scene uses strictly increasing video timestamps with no wrap. A
    // repair may be released long after another frame has started.
    void repair(uint32_t timestamp, uint16_t original, Time released) {
        auto path = std::ranges::lower_bound(paths, timestamp, {}, &Path::timestamp);
        if (path == paths.end() || path->timestamp != timestamp)
            throw std::logic_error("repair outside recorded frames");
        append(Repair{path->id, original, path->micros(released)});
    }
    void received(uint64_t id, unsigned phase, int64_t stamp, int64_t received, size_t bytes, bool shown,
                  bool key) {
        append(Received{id, phase, stamp, received, shown ? unix_us() : 0, bytes, shown, key});
    }
    void loss() { append(Loss{unix_us()}); }
    void cut(bool loss, RateSample sample) { append(Cut{loss, sample}); }
    void flush() {
        if (live)
            return;
        std::ostringstream text;
        for (const auto &event : events)
            std::visit([&](auto &entry) { entry.write(text); }, event);
        for (const auto &path : paths)
            path.write(text);
        output << text.str();
    }
};
} // namespace arc::sim
