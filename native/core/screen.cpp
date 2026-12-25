// SPDX-License-Identifier: MPL-2.0
// Adapted from str0m 6fb25085, src/bwe/screen.rs. See LICENSE-str0m.txt.
#include "screen_model.hpp"
namespace arc {
void Screen::State::grow(double now, double dt, double wan) {
    double q = queue.delay, since = now - cut;
    bool calm = q < 25 && loss < .05;
    if (rate == Rate::Decrease && since < (calm ? 250 : 400)) {
        last_update = now;
        return;
    }
    rate = Rate::Increase;
    if (overused && cut != -infinity && since > (q < 15 && loss < .02 ? 1500 : 4000) && loss < .05)
        overused = false;
    if (dt < .02)
        return;
    const bool near = overused && since < (calm ? 350 : 750);
    if (now - deep_at > 5000)
        deep_rate = 0;
    auto goal = .85 * deep_rate;
    bool capacity = goal > 0 && delay_target >= goal;
    double next = delay_target + 60000 * dt;
    if (!near && !capacity) {
        double growth = delay_target >= 1e7 ? 1.5 - .15 * wan : 1.5;
        if (overused) {
            if (q < 15 && loss < .05 && delay_target < 3e6)
                growth = 2;
            else if (q < 20 && loss < .05)
                growth = 1.65;
            else
                growth = 1.45;
        } else if (ramp > now && loss == 0 && q < 20 && delay_target < 16e6)
            growth = 2;
        next = delay_target * std::pow(growth, dt) + 120000 * dt;
        if (goal > 0 && q < 20 && loss < .02 && sent >= .6 * delay_target && acked >= .9 * sent)
            next = max(next, min(delay_target * std::pow(4., dt), goal));
    }
    if (foreign.explains(q) && loss < .02)
        next = max(next, min(delay_target * std::pow(4., dt), .5 * foreign.maximum()));
    if (acked > 0) {
        double low = min(4 * acked + 2e6, 12e6);
        double clean = max((4. - 2.25 * wan) * acked + 2e6 - 1e6 * wan, low);
        double cap = !overused && loss < .05 ? clean
                     : loss < .06            ? min(2.25 * acked + 1e6, clean)
                                             : 1.5 * acked + 5e5;
        if (next > cap)
            next = max(cap, delay_target);
    }
    if (shallow && shallow->delivered > 0) {
        if (now - shallow->loaded > 5000)
            shallow->delivered = max(shallow->delivered, 2e6);
        // A longer queue has to drain, so it leaves less room than a short one.
        const double share = (q < 20 ? 1. : .90) + .10 * shallow->clean / 1000;
        next = min(next, shallow->delivered * share);
    }
    delay_target = bound(next);
    last_update = now;
}
void Screen::State::delay_control(double now) {
    if (last_update == -infinity)
        last_update = now;
    double dt = clamp((now - last_update) / 1000, 0., 1.);
    auto wan = rtt > 0 ? clamp((min(min_rtt, prior_rtt) - 20) / 60, 0., 1.) : 0.;
    const double q = queue.delay;
    bool still = idle();
    if (still) {
        was_idle = true;
        ramp = -infinity;
    } else if (was_idle && sent >= .4 * delay_target) {
        was_idle = false;
        idle_exit = now;
        if (!overused && loss == 0 && q < 20 && wan < .35)
            ramp = now + 1000;
    }
    bool recent = now - idle_exit < 250 && q <= 135;
    bool signal = queue.changing(now), semi = quiet(now);
    bool severe = signal && !recent && gap();
    if (foreign.explains(q) && !severe) {
        trend.usage = Usage::Normal;
        grow(now, dt, wan);
        return;
    }
    // A queue that already drains needs no lower rate.
    const bool high_queue = !semi && signal && q > 95 && drained <= 20;
    const bool trend_over = trend.usage == Usage::Over;
    bool over = !still && (high_queue || severe);
    if (!trend_over && !over) {
        if (trend.usage == Usage::Under || (!still && signal && q > 75)) {
            rate = Rate::Hold;
            last_update = now;
        } else
            grow(now, dt, wan);
        return;
    }
    trend.usage = Usage::Normal;
    if (still) {
        last_update = now;
        return;
    }
    bool isolated = now - last_over >= 1000;
    last_over = now;
    if (isolated && semi) {
        last_update = now;
        return;
    }
    rate = Rate::Decrease;
    overused = true;
    ramp = -infinity;
    bool high = !semi && signal && q > 75;
    double ref = path > 0 ? path : delay_target;
    if (fast > 0 && fast < ref) {
        if (severe)
            ref = fast;
        else if (high)
            ref = max(fast, .6 * ref);
    }
    double since = now - cut;
    bool after = latest_send == -infinity || latest_send >= cut;
    bool urgent = severe && since >= 120 && .8 * ref < .7 * delay_target;
    if (!(since >= 220 && after) && since < 450 && !urgent)
        return;
    bool limited =
        !severe && !high && sent > 0 && sent < .75 * delay_target && (acked <= 0 || acked >= .5 * sent) &&
        ((since >= 1000 && (q <= 75 || semi) && loss < .06) || (q <= 75 && loss < .05 && acked >= .7 * sent));
    double candidate = .8 * ref;
    if (!severe &&
        ((q <= 95 && loss < .05 && (recent || (sent > 0 && acked < .35 * sent))) || target < delay_target))
        candidate = max(candidate, .75 * delay_target);
    delay_target = bound(limited ? .8 * delay_target : min(candidate, .8 * delay_target));
    last_delay = {trend_over ? trend.crossing : trend.prior,
                  trend_over ? trend.crossing_threshold : trend.threshold, trend_over, high_queue, severe};
    ++cuts.delay;
    cut = last_update = now;
}
void Screen::State::loss_control(double now) {
    // The first cut of a motion can come before anything is known about the path.
    if (shallow && shallow->unknown && path > 0) {
        shallow->delivered = path;
        shallow->unknown = false;
    }
    loss_start = min(loss_start, now);
    auto elapsed = now - loss_start;
    auto total = received + missing;
    if (total < 100 && !(total >= 20 && (elapsed >= 250 || missing >= 10)) && elapsed < 500)
        return;
    loss_start = now;
    if (!total)
        return;
    auto ratio = double(missing) / total;
    bool sparse = total < 15 || missing < 3;
    received = missing = 0;
    if (!sparse || ratio < .02)
        loss = ratio;
    double q = queue.delay;
    if (shallow) {
        auto &s = *shallow;
        bool loaded = total >= 20 && acked >= .9 * target;
        if (loaded)
            s.loaded = now;
        if (ratio > .08 || (ratio >= .02 && acked < .9 * sent) ||
            q >= clamp(s.burst * 8000 / target, 15., 40.))
            s.clean = 0;
        else if (loaded && ratio < .02) {
            s.clean = min(2000., s.clean + min(250., elapsed));
            if (s.clean == 2000 && acked > 1.05 * s.delivered)
                shallow.reset();
        }
    }
    if (ratio > .10 && !sparse && !idle()) {
        if (now - loss_cut < 350 || now - cut < 250)
            return;
        bool filled = sent >= .9 * target;
        double base = (q > 60 || filled) && path > 0 && path < target ? path : target;
        loss_target = bound(base * max(.72, 1. - .5 * ratio));
        delay_target = min(delay_target, loss_target);
        overused = true;
        if (q < 100) {
            auto burst = pacing().burst_bytes;
            shallow = Shallow{max(burst / 2., 2400.), filled || now - idle_exit < 350 ? path : 0, now};
            shallow->unknown = path <= 0;
        }
        rate = Rate::Decrease;
        ++cuts.loss;
        cut = loss_cut = now;
    } else if (ratio < .02)
        loss_target = limit;
    else if (ratio <= .08 && loss_target < limit && q < 85)
        loss_target = bound(loss_target * 1.35 + 5e5);
}
void Screen::State::combine(double now) {
    double combined = min(delay_target, loss_target);
    double q = queue.delay;
    if (!idle() && !quiet(now) && overused && queue.changing(now) && (q > 130 || gap()) &&
        !foreign.explains(q)) {
        double ref = path > 0 ? path : combined;
        if (fast > 0 && fast < ref && sent >= 2.5e6 && fast < .38 * sent)
            ref = fast;
        combined = min(combined, max(bound(ref * (q > 150 ? .35 : .55)), bound(.55 * delay_target)));
    }
    auto before = target;
    target = bound(combined);
    if (target < .66 * before && path > 0) {
        deep_rate = now - deep_at <= 5000 ? max(path, deep_rate) : path;
        deep_at = now;
    }
}
Screen::Screen(double initial, double desired) : state(std::make_unique<State>(initial, desired)) {}
Screen::~Screen() = default;
void Screen::desired(double bps) {
    auto &s = *state;
    s.limit = ceiling(bps);
    s.delay_target = s.bound(s.delay_target);
    s.loss_target = s.bound(s.loss_target);
    s.target = min(s.delay_target, s.loss_target);
}
RateCuts Screen::cuts() const {
    return state->cuts;
}
RateSample Screen::sample(double now) const {
    auto &s = *state;
    return {now, s.idle_exit, s.sent, s.acked, s.fast, s.shallow ? s.shallow->delivered : 0,
            s.queue.delay, s.last_delay};
}
Pace Screen::pacing() const {
    return state->pacing();
}
double Screen::estimate() const {
    return state->target;
}
VideoProgress Screen::progress() const {
    auto &s = *state;
    return {s.target, s.sent_bytes, s.delivered_bytes, s.cuts.loss + s.cuts.delay};
}
double Screen::least_round_trip() const {
    auto rtt = min(state->min_rtt, state->prior_rtt);
    return rtt < infinity ? rtt : 0;
}
double Screen::queueing() const {
    return state->queue.delay;
}
double Screen::standing_queue() const {
    return state->standing;
}
double Screen::loss_rate() const {
    return state->loss;
}
void Screen::sent(size_t bytes, double now) {
    auto &s = *state;
    s.sent_bytes += bytes;
    if (now - s.newest_send >= 150) {
        s.before = s.newest_send;
        s.motion = infinity;
        s.path = s.fast = 0;
        if (s.shallow)
            s.shallow->unknown = false;
    }
    s.newest_send = now;
    if (s.outgoing.add(now, now, bytes, 20)) {
        auto bps = s.outgoing.rate(now, 350, false);
        if (bps > 0)
            s.sent = smooth(s.sent, bps);
    }
}
void Screen::round_trip(double rtt, double now) {
    if (rtt <= 0)
        return;
    auto &s = *state;
    s.recent_rtt = s.rtt > 0 ? min(s.rtt, rtt) : rtt;
    s.rtt = rtt;
    if (now - s.rtt_start >= 5000) {
        s.prior_rtt = now - s.rtt_start >= 10000 ? rtt : s.min_rtt;
        s.min_rtt = rtt;
        s.rtt_start = now;
    } else
        s.min_rtt = min(s.min_rtt, rtt);
    if (s.trend.deltas || s.overused || rtt >= 20)
        return;
    double start = s.bound(rtt >= 15 ? 1e7 : s.limit >= 3e7 ? 18e6 : 12e6);
    if (start > s.delay_target) {
        s.delay_target = start;
        s.target = min(s.delay_target, s.loss_target);
    }
}
void Screen::update(std::span<const Delivery> records, double now) {
    auto &s = *state;
    std::optional<double> newest_delay;
    double longest = -infinity;
    double latest_send = -infinity;
    auto previous = s.highest;
    for (auto &d : records) {
        if (!s.highest || d.id > *s.highest)
            s.highest = d.id;
        if (!d.arrival_ms) {
            if (!previous || d.id > *previous)
                ++s.missing;
            continue;
        }
        double arrival = *d.arrival_ms, delay = arrival - d.sent_ms;
        s.delivered_bytes += d.bytes;
        if (d.sent_ms > s.before)
            s.motion = min(s.motion, arrival);
        s.incoming.add(arrival, d.sent_ms, d.bytes, 10);
        if (s.queue.start != -infinity) {
            double queued = max(0., delay - s.queue.base());
            if (arrival - s.newest - queued >= 20) {
                s.wake = arrival;
                s.held = queued;
            }
            s.held = arrival - s.wake < min(queued, 20.) ? min(s.held, queued) : 0;
        }
        newest_delay = delay - s.held;
        longest = max(longest, delay);
        s.drained = longest - delay;
        s.newest = max(s.newest, arrival);
        s.received++;
        latest_send = max(latest_send, d.sent_ms);
        s.trend.add(d.sent_ms, arrival - s.held);
    }
    if (newest_delay) {
        s.queue.update(*newest_delay, now);
        s.standing += (s.queue.delay - s.standing) * (1 - std::exp((s.standing_at - now) / 1000));
        s.standing_at = now;
        s.latest_send = latest_send;
        double slow = s.incoming.rate(s.newest, 350, true);
        if (slow > 0)
            s.acked = smooth(s.acked, slow);
        if (s.motion < infinity) {
            double path = s.incoming.rate(s.newest, 350, true, s.motion),
                   fast = s.incoming.rate(s.newest, 120, true, s.motion);
            if (path > 0)
                s.path = smooth(s.path, path);
            if (fast > 0)
                s.fast = fast;
        }
    }
    if (s.queue.start != -infinity && s.acked > 0)
        s.foreign.update(s.queue.delay, s.sent, s.acked, s.loss, now);
    s.delay_control(now);
    s.loss_control(now);
    s.combine(now);
}
} // namespace arc
