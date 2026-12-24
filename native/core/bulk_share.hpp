// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "screen.hpp"
#include "session.hpp"
#include <algorithm>
#include <deque>
#include <optional>

namespace arc {
// SCTP keeps filling the path's queue until packets are lost. That delays
// video and cuts its estimate, so a file transfer can crowd out video. Once
// the path is full, divide its measured capacity between the two.
class BulkShare {
    using Time = Clock::time_point;
    // Video's part of the capacity while it has a picture to send. It gets
    // half of a slow path.
    static constexpr double video_part = .6, slow_part = .5, slow = 10e6;
    // An encoder aims below the estimate.
    static constexpr double encoded = .9;
    // Together they use less than the capacity, so the queue stays short.
    static constexpr double load = .98;
    // From time to time they use a little more, to see if that gets through.
    static constexpr double excess = .04, largest_excess = .25;
    static constexpr std::chrono::milliseconds trial{500};
    static constexpr std::chrono::seconds hold{3};
    // A short disturbance looks like a slower path. Soon after a drop like
    // this they try the former capacity once.
    static constexpr double drop = .1;
    static constexpr std::chrono::seconds retry{1};
    // The queue of a single burst drains sooner.
    static constexpr std::chrono::milliseconds queue_limit{10}, standing{200};
    // A rate covers several reports. A new one takes a round trip more to show.
    static constexpr std::chrono::milliseconds window{350}, settling{500};

    // Bytes since the start
    struct Totals {
        Time at;
        double video, bulk, delivered;
    };
    // The last two windows
    std::deque<Totals> totals;
    std::optional<Time> queued;
    uint64_t cuts = 0;
    double estimate = 0, sent = 0, allowed = 0, capacity = 0, former = 0, extra = 0;
    Time busy{}, rated{}, settled{}, next{};

    static double seconds(Clock::duration time) { return std::chrono::duration<double>(time).count(); }
    double most_video() const {
        return video_part * capacity - (video_part - slow_part) * std::min(capacity, slow);
    }
    // Add up what bulk data was allowed to send, before its rate changes.
    void advance(Time now) {
        for (auto end : {std::clamp(busy, rated, now), now}) {
            allowed += rate(rated) * seconds(end - rated);
            rated = end;
        }
    }
    void use(double value, Time now) {
        former = value < (1 - drop) * capacity ? std::max(former, capacity) : 0;
        capacity = value;
        extra = 0;
        settled = now + settling;
        next = now + (former ? retry : hold);
    }

  public:
    // Call for each picture. Bulk data makes room before a queue can form.
    void picture(size_t bytes, Time now) {
        advance(now);
        if (estimate)
            busy = std::max(busy, now) + std::chrono::duration_cast<Clock::duration>(
                                             std::chrono::duration<double>(bytes * 8 / estimate));
    }
    // Call after each report on the video, and every 100 ms without one, while
    // bulk data waits. SCTP counts the bytes that its peer acknowledged and
    // measures the queue.
    void update(VideoProgress video, uint64_t acknowledged, Clock::duration queue, Time now) {
        if (totals.empty()) {
            rated = now;
            settled = now + settling;
        }
        advance(now);
        while (totals.size() > 1 && totals[1].at <= now - 2 * window)
            totals.pop_front();
        totals.push_back({now, double(video.sent), allowed, double(video.delivered + acknowledged)});
        bool cut = cuts != video.cuts;
        cuts = video.cuts;
        estimate = video.estimate;
        if (queue < queue_limit)
            queued.reset();
        else if (!queued)
            queued = now;
        if (totals.size() == 1)
            return;
        auto middle = std::ranges::upper_bound(totals, now - window, {}, &Totals::at);
        const auto &half = middle == totals.begin() ? *middle : *std::prev(middle);
        auto bps = [](const Totals &from, const Totals &to, double Totals::*bytes) {
            return (to.*bytes - from.*bytes) * 8 / seconds(to.at - from.at);
        };
        sent = bps(half, totals.back(), &Totals::video);
        if (now < settled)
            return;

        double delivered = bps(half, totals.back(), &Totals::delivered);
        double through = std::min(1., delivered / (sent + bps(half, totals.back(), &Totals::bulk)));
        // Pictures are uneven. A slower path delivers less in both windows.
        double most = std::max(delivered, bps(totals.front(), half, &Totals::delivered));
        bool full = queued && now - *queued >= standing;
        if (!capacity) {
            if (cut || full)
                use(most, now);
        } else if (full && (extra || cut || through < .9)) {
            // Other traffic can also keep a queue without slowing us down.
            use(std::min(capacity, most), now);
        } else if (cut) {
            // Random losses cut the estimate too. A slower path repeats it.
            use(std::clamp(most, capacity * std::max(through, .8), capacity), now);
        } else if (now >= next) {
            if (extra && delivered < capacity * (1 + extra / 2)) {
                use(capacity, now);
            } else if (extra || !queued) {
                capacity = std::max(capacity, extra ? delivered : 0);
                if (former)
                    extra = extra ? 0 : former / capacity - 1;
                else
                    extra = extra ? std::min(2 * extra, largest_excess) : excess;
                if (!extra)
                    former = 0;
                next = now + (extra ? Clock::duration(trial) : hold);
            }
        }
    }
    // The transfer ended. Measure again for the next one.
    void finish() {
        totals.clear();
        capacity = former = extra = 0;
    }
    // Bytes per second for SCTP, or zero to leave it to its own control.
    uint32_t rate(Time now) const {
        if (!capacity)
            return 0;
        double share = encoded * std::min(estimate, most_video());
        double video = now < busy ? share : std::min(sent, share);
        return uint32_t((capacity * (extra ? 1 + extra : load) - video) / 8);
    }
    // The highest video estimate in bits per second, once measured.
    std::optional<double> video_limit() const {
        return capacity ? std::optional(most_video()) : std::nullopt;
    }
};
} // namespace arc
