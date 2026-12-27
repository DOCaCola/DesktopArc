// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "screen.hpp"
#include "session.hpp"
#include <algorithm>
#include <deque>
#include <optional>

namespace arc {
// What SCTP measures on its side of the path
struct BulkProgress {
    uint64_t acknowledged = 0;              // bytes since the start
    Clock::duration lowest{}, round_trip{}; // since the last call or zero, and smoothed
    size_t window = 0;                      // that its own control aims for
    size_t flight = 0;                      // bytes on the path
    unsigned losses = 0;                    // round trips with losses
};
// A temporary admission test leaves the SCTP congestion window intact.
struct BulkWindow {
    enum class Mode { Threshold, Fixed, Probe, Resume, Start };
    size_t bytes = 0;
    Mode mode = Mode::Threshold;
    bool limited() const { return mode == Mode::Fixed || mode == Mode::Probe; }
    bool operator==(const BulkWindow &) const = default;
};
// SCTP keeps filling the path's queue until packets are lost. That delays
// video and cuts its estimate, so a file transfer can crowd out video. Once
// the path is full, divide its measured budget between the two. The queue
// then drains. If it stays or returns while less gets through, other traffic
// keeps it, and only SCTP's own control gets the transfer its part of the path.
class BulkShare {
    using Time = Clock::time_point;
    // Video's part of the budget while it has a picture to send. It gets
    // at least 70% of the first 10 Mb/s.
    static constexpr double video_part = .6, slow_part = .5, slow = 10e6;
    // An encoder aims below the estimate.
    static constexpr double encoded = .9;
    // Together they use less than the budget, so the queue stays short.
    static constexpr double load = .98;
    // Video that uses less leaves the queue to the transfer, which keeps it
    // short on its own.
    static constexpr double light = .1;
    // From time to time they use a little more, to see if that gets through.
    // Without a queue that is likely.
    static constexpr double excess = .1, largest_excess = .4;
    static constexpr std::chrono::seconds hold{3};
    static constexpr std::chrono::milliseconds unhindered{400};
    // Without much video the transfer grows once per round trip as long as
    // nothing waits on the path.
    static constexpr double first_growth = .05, largest_growth = .4, largest_gain = 3;
    static constexpr std::chrono::milliseconds too_long{300};
    static constexpr std::chrono::milliseconds short_queue{4}, unused{1500};
    // The queue of a single burst drains sooner.
    static constexpr std::chrono::milliseconds queue_limit{10}, standing{200};
    // Several bursts can follow each other. A little less than the budget
    // says little until the queue stood for longer.
    static constexpr double much = .8;
    static constexpr std::chrono::milliseconds long_standing{500};
    static constexpr double packet = 1200;
    // A rate covers several reports.
    static constexpr std::chrono::milliseconds window_time{350};
    // Other traffic takes over what the transfer gives up.
    static constexpr double kept = .85;
    static constexpr std::chrono::seconds proof{10};
    static constexpr std::chrono::seconds overflow{10};
    // It probably left when the transfer gets this much more than before.
    static constexpr double more = 1.4, all = .9;
    static constexpr std::chrono::seconds pause{1}, longest_pause{8};
    // A short queue also empties now and then next to other traffic. A long one
    // only does if the transfer caused it.
    static constexpr std::chrono::milliseconds long_queue{40};
    // Room for acknowledgments that wait on their way here. More could fill the
    // way there once they do not.
    static constexpr std::chrono::milliseconds longest_way_back{40};
    static constexpr double drift = 1e-4;
    static constexpr double rest = .3;

    // Bytes since the start
    struct Totals {
        Time at;
        double video, delivered;
    };
    std::deque<Totals> totals;
    enum class Finding { Pending, Drained, Shared };
    struct Check {
        double trial;
        size_t prior;
        double delivered;
        Clock::duration queue;
        size_t flight, ceiling;
        bool moving;
        std::optional<Time> drained;
        std::optional<Clock::duration> least;
        Time last_fall{};
    };
    std::optional<Check> check;
    std::optional<Time> queued;
    Time stood{}, stood_short{};
    std::optional<Time> lost, shared;
    std::optional<Clock::duration> base;
    BulkProgress path;
    // The delays of messages on one way in seconds. They contain the difference
    // between the clocks, so only a change tells something.
    struct Way {
        Time at, reached; // the last message, and the last one with the least delay
        double least;
        std::array<double, 3> last;
        size_t count = 0;
        double mean = 0; // wait
        Way(double delay, Time now) : at(now), reached(now), least(delay) { last.fill(delay); }
        void add(double delay, Time now) {
            least += drift * seconds(now - at);
            at = now;
            if (delay <= least) {
                least = delay;
                reached = now;
            }
            last[count++ % last.size()] = delay;
        }
        double latest() const { return last[(count - 1) % last.size()]; }
    };
    std::optional<Way> incoming, outgoing;
    // The least delay of both ways together, which does not depend on the clocks
    double least_both = 1e9;
    Time seen{}, stepped{};
    // Round trips above the lowest, and what of it is on the way there
    Clock::duration above{}, queue{};
    double estimate = 0, sent = 0, budget = 0, extra = 0;
    // The budget before other traffic came, and what got through at the last check
    double alone = 0, checked = 0;
    double growth = 0, gain = 1;
    Time next_growth{}, grown{};
    // Allow time for the measurement to settle before remembering a clean rate.
    double lowered = 0;
    Time proven{};
    Time busy{}, settled{}, next{}, early{};
    Clock::duration paused = pause;
    // Who controls does not depend on the measured budget.
    bool owner = false;
    size_t aim = 0;
    BulkWindow::Mode handover = BulkWindow::Mode::Threshold;
    // Keep the rate before the first check. A test can
    // censor the file's own delivery for many round trips.
    double uncut = 0, capacity = 0;
    bool released = false, standing_at_release = false;
    std::optional<Time> restart_full;

    // A previous file can have measured a slower path. Once SCTP fills
    // that window for a round trip without a queue, let slow start continue.
    // A handover during competition has its own threshold.
    void restart(Time now, bool measured) {
        if (!aim || released || path.flight < aim || queue >= short_queue) {
            restart_full.reset();
        } else if (!restart_full) {
            restart_full = now;
        } else if (measured && now - *restart_full >= path.round_trip) {
            aim = std::min<size_t>(aim + aim / 2, UINT32_MAX);
            restart_full.reset();
        }
    }


    static double seconds(Clock::duration time) { return std::chrono::duration<double>(time).count(); }
    static Clock::duration duration(double seconds) {
        return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
    }
    // Seconds from a time of this clock to one of the other side's
    static double difference(uint64_t other_us, Time time) {
        const auto here = std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count();
        return double(int64_t(other_us - uint64_t(here))) / 1e6;
    }
    void add(std::optional<Way> &way, const std::optional<Way> &other, double delay, Time now) {
        if (!way)
            way.emplace(delay, now);
        way->add(delay, now);
        if (other) {
            least_both = std::min(least_both, delay + other->latest());
            way->mean += (std::max(waited(*way, *other, delay), 0.) - way->mean) / 8;
        }
    }
    // How long a message with this delay waited. Clocks that drift apart make
    // one way look longer and the other one shorter. So the way without a queue
    // tells what the other one takes without a queue.
    double waited(const Way &way, const Way &other, double delay) const {
        const double old = seconds(way.at - way.reached), other_old = seconds(other.at - other.reached);
        const double risen = std::max(way.least + other.least - least_both, 0.);
        return delay - way.least + (old + other_old > 0 ? risen * old / (old + other_old) : 0);
    }
    // Single messages wait behind a picture. A queue makes all of them wait.
    Clock::duration wait_here() const {
        return incoming && outgoing ? duration(waited(*incoming, *outgoing, *std::ranges::min_element(incoming->last)))
                                    : Clock::duration::zero();
    }
    Clock::duration wait_there() const { return duration(waited(*outgoing, *incoming, outgoing->latest())); }
    double most_video() const {
        const auto available = check ? check->trial : budget;
        const double first = std::min(available, slow);
        const double current = video_part * available - (video_part - slow_part) * first;
        return std::max(current, .7 * first);
    }
    // A new rate takes a round trip and the reports on it to show.
    Clock::duration settling() const { return window_time + path.lowest + std::chrono::milliseconds(100); }
    bool moving(Time now) const { return now < busy || sent >= light * (check ? check->trial : budget); }
    // Bits per second for bulk data
    double rate(Time now) const {
        const double available = check ? check->trial : budget;
        if (!moving(now))
            return available * gain - sent;
        const double share = encoded * std::min(estimate, most_video());
        return std::max(available * (extra ? 1 + extra : load) - (now < busy ? share : std::min(sent, share)), 0.);
    }
    // Bits per second between two points in time
    double speed(double Totals::*bytes, Time from, Time to) const {
        auto entry = [&](Time at) {
            auto after = std::ranges::upper_bound(totals, at, {}, &Totals::at);
            return after == totals.begin() ? *after : *std::prev(after);
        };
        auto a = entry(from), b = entry(to);
        return b.at > a.at ? (b.*bytes - a.*bytes) * 8 / seconds(b.at - a.at) : 0;
    }
    void use(double value, Time now) {
        // No delivery means we keep the last measured rate.
        if (value)
            budget = value;
        owner = true;
        extra = growth = 0;
        gain = 1;
        if (outgoing)
            outgoing->mean = 0;
        settled = now + settling();
        next = now + hold;
    }
    void begin(double delivered, Time now) {
        // A measurement while testing is never fed into a second cut.
        const auto prior = owner ? window(now).bytes : 0;
        uncut = std::max({uncut, capacity, delivered});
        const auto trial = owner ? std::min(budget, delivered) : delivered;
        // A picture can replace the bytes we remove. Keep the ordinary
        // allocation beside video and make a deeper cut on a file-only path.
        const bool motion = now < busy || sent >= light * trial;
        const auto flight = path.flight;
        const auto limit = std::max(size_t(2 * packet), motion ? flight : flight / 4);
        const auto wait = incoming && outgoing ? wait_there() : queue;
        check = Check{trial, prior, delivered, wait, flight, limit, motion, {}, {}};
        owner = true;
        extra = growth = 0;
        gain = 1;
        check->ceiling = std::min(limit, file_window(now));
    }
    Finding file_relief(const Check &c, Clock::duration wait) const {
        // Removing a flight of bytes at the pre-check delivery rate
        // cannot account for more than the queue that was there.
        const auto removed = c.flight - std::min(c.flight, path.flight);
        const double expected = std::min(seconds(c.queue), removed * 8. / c.delivered);
        if (expected < seconds(queue_limit) || seconds(c.queue - wait) < (1 - rest) * expected)
            return Finding::Shared;
        return Finding::Drained;
    }
    Finding evidence(Time now, bool told) {
        auto &c = *check;
        if (path.flight > c.ceiling + size_t(packet)) {
            c.drained.reset();
            c.least.reset();
            return Finding::Pending;
        }
        if (!c.drained)
            c.drained = now;
        // A late echo can still describe the queue before the cut.
        if (!told || !incoming || seen <= *c.drained)
            return Finding::Pending;

        const auto wait = wait_there();
        if (wait < queue_limit)
            return Finding::Drained;
        if (!c.moving)
            return file_relief(c, wait);
        // Wait for picture bursts to drain. Each new low needs its own
        // round trip and reporting allowance before we can call it steady.
        if (wait < long_queue && wait < c.queue * rest)
            return Finding::Drained;
        if (!c.least || wait < *c.least) {
            c.least = wait;
            c.last_fall = now;
        }
        const auto steady = *base + std::chrono::milliseconds(150);
        return now - c.last_fall >= steady ? Finding::Shared : Finding::Pending;
    }
    void hand_back(Time now) {
        using Mode = BulkWindow::Mode;
        const auto &c = *check;
        if (!c.prior) {
            release(0, c.delivered, now, Mode::Resume);
        } else if (c.moving || moving(now)) {
            // Reserve room for the video and set only a threshold.
            // SCTP keeps its current congestion window, including any loss.
            const double half = (alone ? alone : uncut) / 2;
            const double bulk = std::max(half - sent, half * (1 - video_part));
            const auto threshold = size_t(bulk / 8 * seconds(path.round_trip));
            release(std::max(c.prior, threshold), c.delivered, now);
        } else {
            release(c.prior, c.delivered, now, Mode::Start);
        }
    }
    double part() const { return alone ? std::min(alone / 2, lowered) : lowered; }
    // Other traffic keeps the queue.
    void release(size_t window, double delivered, Time now,
                 BulkWindow::Mode mode = BulkWindow::Mode::Threshold) {
        handover = mode;
        aim = window;
        checked = delivered;
        budget = extra = 0;
        owner = false;
        released = true;
        standing_at_release = true;
        check.reset();
        settled = now + settling();
        early = now + pause;
        next = now + paused;
        paused = std::min<Clock::duration>(2 * paused, longest_pause);
    }

  public:
    // Call for a message with the time in microseconds at which the other side
    // sent it.
    void received(uint64_t sent_us, Time now) { add(incoming, outgoing, -difference(sent_us, now), now); }
    // Call when the other side tells the time in microseconds at which it got a
    // message from here.
    void arrived(Time sent, uint64_t received_us) { add(outgoing, incoming, difference(received_us, sent), sent); }
    // Call for each picture. Bulk data makes room before a queue can form.
    void picture(size_t bytes, Time now) {
        if (estimate)
            busy = std::max(busy, now) + duration(bytes * 8 / estimate);
    }
    // Call after each report on the video, and every 100 ms without one, while
    // bulk data waits.
    void update(VideoProgress video, BulkProgress progress, Time now) {
        const bool starting = totals.empty();
        if (starting)
            settled = now + settling();
        while (totals.size() > 1 && totals[1].at <= now - std::chrono::seconds(2))
            totals.pop_front();
        totals.push_back({now, double(video.sent), double(video.delivered + progress.acknowledged)});
        estimate = video.estimate;
        const bool measured = progress.lowest > Clock::duration::zero();
        if (measured) {
            base = std::min(base.value_or(progress.lowest), progress.lowest);
            // Acknowledgments wait on their way here as well.
            above = std::max(progress.lowest - *base - wait_here(),
                             Clock::duration::zero());
        } else
            progress.lowest = path.lowest;
        if (progress.losses != path.losses)
            lost = now;
        path = progress;
        // A queue that predates the transfer cannot measure its budget.
        // Leave slow start to SCTP until the usual checks can reclaim the path.
        if (starting && incoming && outgoing && outgoing->count >= outgoing->last.size() &&
            duration(waited(*outgoing, *incoming, std::ranges::min(outgoing->last))) >= long_queue)
            release(UINT32_MAX, 0, now);
        // A new report on the way there
        const bool told = outgoing && outgoing->at > seen;
        if (told)
            seen = outgoing->at;
        queue = outgoing ? std::min(above, wait_there()) : above;
        // Under a temporary limit only the actual delay can end the test.
        // Charging three packet times at the reduced rate can hide the queue.
        const double reference = check || released ? 0 : capacity;
        const auto longest = queue_limit + duration(reference ? 3 * packet * 8 / reference : 0);
        if (!base || queue < longest)
            queued.reset();
        else if (measured || told) {
            if (!queued)
                queued = now;
            stood = now;
        }
        // Less than this is chance.
        const auto little = short_queue + duration(reference ? 2 * packet * 8 / reference : 0);
        if (queue >= little)
            stood_short = now;
        sent = speed(&Totals::video, now - window_time, now);
        const double delivered = speed(&Totals::delivered, now - window_time, now);
        const auto required = owner && delivered >= much * budget ? long_standing : standing;
        const bool full = queued && (measured || told) && now - *queued >= required;
        // Other traffic also shows in the average on a short queue, which empties now and then.
        const bool overflows = lost && now - *lost < overflow;
        const bool crowded = told && owner && !check && reference && outgoing->mean >= seconds(queue_limit) + 2 * packet * 8 / reference &&
                             (moving(now) || overflows);
        if (check) {
            const auto finding = evidence(now, told);
            if (finding == Finding::Pending)
                return;
            if (finding == Finding::Shared) {
                hand_back(now);
                return;
            }
            // Only a drained queue can establish the path rate.
            const double trial = check->trial;
            const bool limited = check->prior && budget < capacity;
            check.reset();
            // The samples for this queue now belong to the completed test.
            // A new test must start from unrestricted delivery.
            queued.reset();
            if (!limited)
                capacity = trial;
            use(trial, now);
            uncut = 0;
            paused = pause;
            lowered = trial;
            proven = now + proof;
            if (released)
                next = now + settling();
            released = false;
        } else if (!owner) {
            restart(now, measured);
            // While delivering less than before the cut and still seeing
            // the same long queue, do not drain the pipe a second time.
            // Resume testing if the queue recedes or throughput returns.
            if (queue < long_queue && (measured || told))
                standing_at_release = false;
            const bool competing = released && standing_at_release &&
                                   (!uncut || delivered < kept * uncut);
            const bool gone = released && now >= settled && now - stood >= unused && sent < light * delivered && queue < short_queue;
            if (full && delivered && !competing && now >= settled &&
                (now >= next || (now >= early && delivered >= std::min(more * checked, alone ? all * alone : 1e12)))) {
                begin(delivered, now);
            } else if (gone && delivered) {
                capacity = delivered;
                use(delivered, now);
                uncut = 0;
                released = false;
            }
        } else if (full && now >= settled) {
            const double before = speed(&Totals::delivered, std::max(*queued, now - window_time), now);
            begin(before ? before : budget, now);
        } else if (crowded && now >= settled) {
            // The average-delay branch can cut our budget. Keep its censored
            // delivery out of both the path measurement and the burst delay.
            use(std::min(budget, std::max(delivered, overflows ? part() : 0)), now);
            shared = now;
        } else if (now >= settled) {
            if (!moving(now)) {
                if (delivered > budget) {
                    gain = std::max(gain * budget / delivered, 1.);
                    budget = delivered;
                }
                const bool short_wait = (measured && path.lowest - *base < little) ||
                                        (told && seen >= stepped + *base && wait_there() < little);
                // After losses SCTP uses less than the window.
                const bool used = path.flight >= kept * double(window(now).bytes);
                if (short_wait && used && now >= next_growth) {
                    stepped = now;
                    growth = growth ? std::min(2 * growth, largest_growth) : first_growth;
                    gain = std::min(gain * (1 + growth), largest_gain);
                    next_growth = now + path.lowest;
                    grown = now;
                } else if (short_wait) {
                    grown = now;
                } else if (growth && now - grown >= too_long) {
                    // The last step was too large.
                    gain = std::max(gain / (1 + growth), 1.);
                    growth = 0;
                }
            } else if (now >= next || (!extra && now - std::max(stood_short, settled) >= unhindered)) {
                if (extra && delivered < budget * (1 + extra / 2)) {
                    use(budget, now);
                } else if (extra || !queued) {
                    budget = std::max(budget, extra ? delivered : 0);
                    extra = extra ? std::min(2 * extra, largest_excess) : excess;
                    next = now + settling();
                }
            }
            capacity = std::max(capacity, budget);
            if (now >= proven && (!shared || now >= *shared + proof)) {
                alone = capacity;
                paused = pause;
                released = false;
            }
        }
    }
    // The transfer ended. Measure again for the next one.
    void finish() {
        if (totals.empty())
            return;
        // The restart window sets SCTP's slow-start threshold. Let the next
        // transfer grow up to the last known path rate, or freely on a path
        // we never measured. Repeated idle flushes must keep that threshold.
        const double known = capacity ? capacity : alone;
        if (handover != BulkWindow::Mode::Threshold)
            aim = 0;
        if (known && base)
            aim = size_t(std::min(known / 8 * seconds(*base + queue_limit), double(UINT32_MAX)));
        else if (!aim)
            aim = UINT32_MAX;
        restart_full.reset();
        totals.clear();
        owner = false;
        capacity = budget = extra = alone = checked = 0;
        handover = BulkWindow::Mode::Threshold;
        uncut = 0;
        released = false;
        check.reset();
        queued.reset();
        next = early = proven = {};
        paused = pause;
    }
    BulkWindow window(Time now) const {
        if (!owner)
            return {aim, handover};
        if (check)
            return {check->ceiling, BulkWindow::Mode::Probe};
        return {file_window(now), BulkWindow::Mode::Fixed};
    }
  private:
    size_t file_window(Time now) const {
        // Acknowledgments wait on their way here.
        const auto empty = *base + std::min(duration(incoming ? incoming->mean : 0), Clock::duration(longest_way_back));
        auto time = moving(now) ? std::min(path.round_trip, empty + queue_limit) : empty + std::chrono::milliseconds(8);
        return size_t(std::max(rate(now) / 8 * seconds(time), packet) + packet);
    }
  public:
    // The highest video estimate in bits per second, once measured.
    std::optional<double> video_limit() const { return owner ? std::optional(most_video()) : std::nullopt; }
};
} // namespace arc
