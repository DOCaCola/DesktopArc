// SPDX-License-Identifier: MPL-2.0
// Adapted from str0m 6fb25085, src/bwe/screen.rs. See LICENSE-str0m.txt.
#pragma once
#include "screen.hpp"
#include <algorithm>
#include <cmath>
#include <deque>
#include <limits>
#include <utility>
namespace arc {
namespace screen_detail {
using std::clamp;
using std::max;
using std::min;
constexpr double infinity = std::numeric_limits<double>::infinity();
constexpr double minimum = 300000;
inline double ceiling(double desired) {
    return desired == 0 ? 1e10 : max(minimum, desired);
}
inline double smooth(double prior, double rate) {
    if (prior <= 0)
        return rate;
    double alpha = rate < prior ? .55 : .35;
    return prior * (1 - alpha) + rate * alpha;
}
struct RateWindow {
    struct Bucket {
        double first, at, sent;
        size_t bytes;
    };
    std::deque<Bucket> buckets;
    bool add(double at, double sent, size_t bytes, double width) {
        if (!buckets.empty()) {
            auto &b = buckets.back();
            if (at >= b.first && at - b.first < width) {
                b.at = max(b.at, at);
                b.sent = max(b.sent, sent);
                b.bytes += bytes;
                return false;
            }
        }
        if (buckets.size() == 64)
            buckets.pop_front();
        buckets.push_back({at, at, sent, bytes});
        return true;
    }
    // A long wait between reports should include a pause by the sender but
    // exclude a solitary receiver stall. Compare the two largest silences.
    // Buckets before SINCE do not count.
    double rate(double now, double window, bool arrivals, double since = -infinity) const {
        const Bucket *first = nullptr, *recent = nullptr;
        for (auto &b : buckets)
            if (b.at < now && b.first >= since) {
                if (now - b.at <= window && (!first || b.at < first->at))
                    first = &b;
                if (now - b.at <= 1000 && (!recent || b.at > recent->at))
                    recent = &b;
            }
        if (!first)
            first = recent;
        if (!first)
            return 0;
        auto prev = *first;
        double span = 0, longest = 0, second = 0, gap = 0, sender_gap = 0, used = 0;
        size_t bytes = 0;
        for (auto &b : buckets)
            if (b.at > first->at && b.at <= now) {
                bytes += b.bytes;
                auto pause = max(0., b.at - prev.at), quiet = max(0., b.first - prev.at),
                     sender = max(0., b.sent - prev.sent);
                auto count = pause > 120 ? min(pause, sender) : pause;
                span += count;
                if (quiet > longest) {
                    second = longest;
                    longest = quiet;
                    gap = pause;
                    sender_gap = sender;
                    used = count;
                } else
                    second = max(second, quiet);
                if (b.at > prev.at)
                    prev = b;
            }
        if (arrivals)
            span += min(used, gap - longest + min(longest, max(sender_gap, second))) - used;
        else
            span = now - first->at;
        return span >= 40 ? bytes * 8000. / span : 0;
    }
};
enum class Usage { Normal, Over, Under };
struct Trend {
    struct Group {
        double first, last, arrival, end;
    };
    std::optional<Group> current, previous;
    std::deque<std::pair<double, double>> history;
    unsigned deltas = 0, over_count = 0;
    double first = 0, last = 0, accumulated = 0, filtered = 0, threshold = 12.5, prior = 0;
    std::optional<double> over_ms;
    Usage usage = Usage::Normal;
    // Keep the crossing, even if a later group in this report also exceeds
    // the adaptive threshold without triggering a new overuse decision.
    double crossing = 0, crossing_threshold = 0;
    void add(double sent, double arrival) {
        Group g{sent, sent, arrival, arrival};
        if (!current) {
            current = g;
            return;
        }
        auto &c = *current;
        if (sent < c.first)
            return;
        if (sent - c.first <= 5 && arrival - c.arrival <= 35) {
            if (sent >= c.last) {
                c.last = sent;
                c.end = arrival;
            }
            return;
        }
        if (previous) {
            auto ds = c.last - previous->last, da = c.end - previous->end;
            if (ds >= 0 && ds < 1000 && (ds > 0 || da > 5) && da > -1000 && da < 2000)
                update(c.end, da - ds);
        }
        previous = current;
        current = g;
    }
    double slope() const {
        if (history.size() < 5)
            return 0;
        double mx = 0, my = 0, num = 0, den = 0;
        for (auto [x, y] : history) {
            mx += x;
            my += y;
        }
        mx /= history.size();
        my /= history.size();
        for (auto [x, y] : history) {
            num += (x - mx) * (y - my);
            den += (x - mx) * (x - mx);
        }
        return den <= 1e-9 ? 0 : num / den;
    }
    void update(double arrival, double delta) {
        if (!deltas)
            first = last = arrival;
        auto elapsed = clamp(arrival - last, 0., 500.);
        last = arrival;
        deltas = min(deltas + 1, 1000u);
        accumulated += delta;
        filtered = .9 * filtered + (1 - .9) * accumulated;
        if (history.size() == 20)
            history.pop_front();
        history.emplace_back(arrival - first, filtered);
        double trend = min(deltas, 60u) * slope() * 4;
        if (trend > threshold) {
            over_ms = over_ms ? *over_ms + elapsed : elapsed * .5;
            ++over_count;
            if (*over_ms > 85 && over_count > 1 && trend >= prior) {
                over_ms = 0;
                over_count = 0;
                usage = Usage::Over;
                crossing = trend;
                crossing_threshold = threshold;
            }
        } else {
            over_ms.reset();
            over_count = 0;
            usage = trend < -threshold ? Usage::Under : Usage::Normal;
        }
        auto magnitude = std::abs(trend);
        if (magnitude <= threshold + 15) {
            double step = min(100., elapsed);
            threshold +=
                magnitude < threshold ? -.00018 * threshold * step : .0087 * (magnitude - threshold) * step;
            threshold = clamp(threshold, 6., 600.);
        }
        prior = trend;
    }
};
struct Queue {
    double low = infinity, previous = infinity, start = -infinity, anchor = 0, change = -infinity,
           high = infinity, delay = 0;
    double base() const { return min(low, previous); }
    bool changing(double now) const { return now - change < 500; }
    void update(double one_way, double now) {
        if (start == -infinity) {
            previous = anchor = one_way;
            change = now;
            low = one_way;
        }
        if (now - start >= 10000) {
            previous = low;
            low = one_way;
            start = now;
        } else
            low = min(low, one_way);
        delay = max(0., one_way - base());
        if (std::abs(one_way - anchor) >= 3) {
            anchor = one_way;
            change = now;
        } else if (delay > 50 && now - change >= 600) {
            low = previous = anchor = one_way;
            start = now;
            high = infinity;
            delay = 0;
        }
        if (delay > 95)
            high = min(high, now);
        else if (delay <= 75)
            high = infinity;
    }
};
struct Foreign {
    struct Window {
        double start = infinity, a = infinity, b = infinity, peak_delay = 0, sent = 0, acked = 0,
               peak_rate = 0;
        unsigned count = 0;
        bool lossy = false;
    } w;
    double peak = 0, prior = 0, since = infinity;
    std::optional<double> recognized;
    unsigned clear = 0;
    double maximum() const { return max(peak, prior); }
    bool explains(double delay) const {
        return recognized && delay < max(1.5 * *recognized, *recognized + 50);
    }
    void update(double delay, double sent, double acked, double loss, double now) {
        w.start = min(w.start, now);
        auto elapsed = now - w.start;
        auto &half = elapsed < 500 ? w.a : w.b;
        half = min(half, delay);
        w.peak_delay = max(w.peak_delay, delay);
        w.sent += sent;
        w.acked += acked;
        w.peak_rate = max(w.peak_rate, acked);
        w.count++;
        w.lossy |= loss >= .05;
        if (elapsed < 1000)
            return;
        double low = min(w.a, w.b);
        if (low < 25) {
            peak = prior = 0;
            since = now;
        } else {
            since = min(since, now);
            if (now - since >= 15000) {
                prior = peak;
                peak = 0;
                since = now;
            }
            peak = max(peak, w.peak_rate);
        }
        bool stays = low >= 25 && max(w.a, w.b) < 200 && w.b >= .6 * w.a;
        if (w.sent / w.count <= .85 * maximum() && w.acked >= .8 * w.sent && !w.lossy && stays) {
            recognized = min(w.peak_delay, 200.);
            clear = 0;
        } else if (low < 10) {
            if (++clear >= 3)
                recognized.reset();
        } else
            clear = 0;
        w = {};
    }
};
enum class Rate { Increase, Hold, Decrease };
struct Shallow {
    double burst, delivered, loaded, clean = 0;
    // The path was not measured yet at the cut, so its rate is still missing.
    bool unknown = false;
};
} // namespace screen_detail
using namespace screen_detail;
struct Screen::State {
    double limit, delay_target, loss_target, target;
    RateWindow outgoing, incoming;
    double sent = 0, acked = 0, fast = 0, newest = -infinity, wake = -infinity, held = 0;
    uint64_t sent_bytes = 0, delivered_bytes = 0;
    Trend trend;
    Queue queue;
    Foreign foreign;
    double rtt = 0, min_rtt = infinity, prior_rtt = infinity, rtt_start = -infinity;
    // The shorter of the last two. A single long one can come from a radio
    // that paused.
    double recent_rtt = 0;
    RateCuts cuts;
    DelayCut last_delay;
    Rate rate = Rate::Increase;
    bool overused = false, was_idle = false;
    std::optional<Shallow> shallow;
    double deep_at = -infinity, deep_rate = 0, idle_exit = -infinity, ramp = -infinity;
    double last_over = -infinity, cut = -infinity, loss_cut = -infinity, last_update = -infinity,
           latest_send = -infinity;
    double loss_start = infinity, loss = 0;
    unsigned received = 0, missing = 0;
    std::optional<uint64_t> highest;
    // What the path delivered during the current motion, zero while unknown.
    // A motion starts with the first packet after a pause of the sender. When
    // the last packet before it was sent, and when its first packet arrived.
    double path = 0, before = -infinity, motion = infinity, newest_send = -infinity;
    // How far the delay fell from the longest to the newest in the last report.
    double drained = 0;
    // The queueing delay, averaged over about a second.
    double standing = 0, standing_at = -infinity;
    State(double initial, double desired)
        : limit(ceiling(desired)), delay_target(clamp(initial, minimum, limit)), loss_target(limit),
          target(delay_target) {}
    double bound(double x) const { return clamp(x, minimum, limit); }
    bool idle() const { return sent > 0 && sent < 500000 && sent < .5 * delay_target && sent < .5 * target; }
    bool quiet(double now) const {
        return sent > 0 && sent < 2.5e6 && sent < .2 * delay_target && acked >= .5 * sent && loss < .02 &&
               !(queue.changing(now) && now - queue.high >= 1000);
    }
    bool gap() const {
        return queue.delay > 75 && fast > 0 && sent >= 2.5e6 && fast < .55 * sent &&
               (path <= 0 || path < .72 * sent);
    }
    Pace pacing() const {
        bool close = rate == Rate::Decrease || shallow;
        double bps = close      ? max(target * 1.25, 1e6)
                     : overused ? max(target * 1.75, 1.5e6)
                                : max(target * 2.5, 2.5e6);
        if (shallow)
            bps = max(bps, min(1.08 * shallow->delivered, 1.75 * target));
        double bytes = bps / 8;
        double burst;
        if (close)
            burst = max(bytes * .015, clamp(target / 8 * .06, 8192., 24576.));
        else {
            const bool distant = recent_rtt >= 15;
            double floor = overused ? clamp(target / 8 * .06, 12288., 65536.) : distant ? 8192 : 262144;
            burst = max(bytes * .04, floor);
            if (distant)
                burst = min(burst, 12288.);
        }
        if (shallow)
            burst = min(burst, max(shallow->burst, bytes * .005));
        return {bps, size_t(burst)};
    }
    void grow(double now, double dt, double wan);
    void delay_control(double now);
    void loss_control(double now);
    void combine(double now);
};

} // namespace arc
