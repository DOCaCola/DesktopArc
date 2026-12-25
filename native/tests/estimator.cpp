// SPDX-License-Identifier: MPL-2.0
// Adapted from str0m 6fb25085, src/bwe/screen.rs. See core/LICENSE-str0m.txt.
// Runs the estimator on simulated links. What it decides changes what the
// sender sends next, which a recorded trace cannot show.
#include "screen_model.hpp"
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
namespace arc {
// Packets with their arrival, none for a lost one
using Report = std::vector<std::pair<uint64_t, std::optional<double>>>;
// Rates are in Mb/s and times in milliseconds.
struct Simulation {
    Screen screen;
    std::vector<Delivery> packets;
    Simulation(double initial, double desired) : screen(initial * 1e6, desired * 1e6) {}
    uint64_t send(double now, size_t bytes) {
        packets.push_back({packets.size(), now, bytes, {}});
        screen.sent(bytes, now);
        return packets.back().id;
    }
    void feedback(double now, const Report &report) {
        std::vector<Delivery> records;
        for (auto [id, arrival] : report) {
            records.push_back(packets.at(id));
            records.back().arrival_ms = arrival;
        }
        screen.update(records, now);
    }
    double target() const { return screen.estimate() / 1e6; }
    // Clean 20 Mb/s for 5.2 s
    void ramp(double &now, double one_way) {
        for (int round = 0; round < 260; ++round) {
            Report report;
            for (int i = 0; i < 40; ++i) {
                double at = now + i * .5;
                report.push_back({send(at, 1250), at + one_way});
            }
            now += 20;
            feedback(now, report);
        }
    }
};
struct Phase {
    double seconds, demand, capacity;
};
struct Outcome {
    // The estimate at the end and after the first cut
    double target = 0, cut = 0;
    unsigned lost = 0;
};
struct ScreenTest {
    static void require(bool condition, const std::string &what, double value) {
        if (!condition)
            throw std::runtime_error(what + " is " + std::to_string(value));
    }
    // The receiver's Wi-Fi holds every packet for HOLD and then delivers them in
    // a burst, with two of five lost when LOSSY. The screen sends 15 Mb/s on a
    // 100 Mb/s network with an estimate of 50 Mb/s. Feedback pauses with the
    // stall, and the first report after it holds a single packet. Returns the
    // lowest estimate from the stall on.
    static double receiver_stall(double hold, bool lossy) {
        Simulation sim(50, 50);
        const double start = 4000, end = start + hold;
        double idle = 0, last_report = 0, lowest = infinity;
        std::vector<std::optional<double>> arrivals;
        size_t next = 0;
        unsigned held = 0;
        bool resumed = false;
        for (int frame = 0; frame < 360; ++frame) {
            const double now = 1000 + frame * 1000. / 60;
            for (int i = 0; i < 26; ++i) {
                double at = now + i * .1;
                sim.send(at, 1200);
                bool stalled = at >= start && at < end;
                if (stalled && lossy && ++held % 5 < 2) {
                    arrivals.push_back({});
                    continue;
                }
                idle = max(idle, stalled ? end : at) + 1200 * 8 / 100e3;
                arrivals.push_back(idle + 1);
            }
            auto arrived = [&](size_t id) { return arrivals[id] && *arrivals[id] <= now; };
            auto report = [&](size_t newest, double at) {
                Report packets;
                for (; next <= newest; ++next)
                    packets.push_back({next, arrived(next) ? arrivals[next] : std::nullopt});
                sim.feedback(at, packets);
            };
            for (size_t id = next; !resumed && id < arrivals.size(); ++id)
                if (arrived(id) && *arrivals[id] >= end) {
                    report(id, *arrivals[id] + .5);
                    resumed = true;
                }
            if (now - last_report >= 50) {
                auto newest = arrivals.size();
                while (newest > next && !arrived(newest - 1))
                    --newest;
                if (newest > next) {
                    report(newest - 1, now + 1);
                    last_report = now;
                }
            }
            if (now >= start)
                lowest = min(lowest, sim.target());
        }
        return lowest;
    }
    static void stalls() {
        double lowest = receiver_stall(900, true);
        require(lowest >= 6 && lowest < 20, "The estimate after a stall with loss", lowest);
        lowest = receiver_stall(100, false);
        require(lowest >= 10, "The estimate after a short hold", lowest);
    }
    // The link carries nothing for the first 300 ms of a new motion and then
    // just what the screen sends. A backlog of 300 ms stays.
    static void waking_link() {
        Simulation sim(4, 25);
        double now = 1000, highest = 0;
        sim.ramp(now, 10);
        now += 500;
        double idle = now + 300;
        for (int round = 0; round < 20; ++round) {
            Report report;
            for (int i = 0; i < 50; ++i) {
                idle = max(idle, now + i + 10) + 1;
                report.push_back({sim.send(now + i, 1250), idle});
            }
            now += 50;
            sim.feedback(now + 310, report);
            highest = max(highest, sim.screen.state->queue.delay);
        }
        require(highest >= 250, "The queue behind a waking link", highest);
    }
    static void quiet_screen() {
        Simulation sim(4, 50);
        auto &shallow = sim.screen.state->shallow;
        double now = 1000;
        // Motion fills the estimate while a tunnel stalls and drops half of it.
        for (int round = 0; round < 40; ++round) {
            int count = max(20., std::ceil(sim.target() * 25));
            Report report;
            for (int i = 0; i < count; ++i) {
                double at = now + i * 250. / count;
                auto id = sim.send(at, 1250);
                report.push_back({id, i % 2 ? std::nullopt : std::optional(at + 20)});
            }
            now += 250;
            sim.feedback(now + 20, report);
        }
        require(sim.target() <= .5, "The estimate on the failing tunnel", sim.target());
        // The path is clean again, and the still screen sends 100 kb/s.
        for (int i = 0; i < 100; ++i) {
            sim.feedback(now + 40, {{sim.send(now, 1250), now + 20}});
            now += 100;
        }
        require(sim.target() >= 1.7 && shallow, "The estimate of the still screen", sim.target());
        // Motion that gets through ends the limit on bursts.
        sim.ramp(now, 20);
        require(sim.target() >= 5 && !shallow, "The estimate after the motion", sim.target());
    }
    static void shallow_recovery() {
        Simulation sim(4, 20);
        auto &shallow = sim.screen.state->shallow;
        shallow = Shallow{4000, 4e6, 1000};
        double now = 1000;
        // Sparse updates cannot show more capacity.
        for (int i = 0; i < 6; ++i) {
            sim.feedback(now + 10, {{sim.send(now, 1200), now + 5}});
            now += 500;
        }
        require(sim.target() == 4, "The estimate after sparse updates", sim.target());
        auto burst = sim.screen.pacing().burst_bytes;
        require(burst == 4000, "The burst after sparse updates", burst);
        // The rate that got through before allows a small probe.
        for (int round = 0; round < 16; ++round) {
            Report report;
            for (int i = 0; i < 100; ++i) {
                double at = now + i * 2.5;
                report.push_back({sim.send(at, 1250), at + 5});
            }
            now += 250;
            sim.feedback(now + 5, report);
        }
        require(sim.target() > 4.5 && sim.target() < 4.7 && shallow, "The estimate of the probe",
                sim.target());
        // More traffic gets through on the faster path.
        sim.ramp(now, 5);
        require(sim.target() == 20 && !shallow, "The estimate on the faster path", sim.target());
        auto pace = sim.screen.pacing().bps;
        require(pace == 50e6, "The pace on the faster path", pace);
    }
    // Video at 60 pictures a second. The link drops packets that would wait
    // longer than BUFFER, and feedback leaves every 50 ms.
    static std::vector<Outcome> run_link(Simulation &sim, double round_trip, double buffer,
                                         const std::vector<Phase> &phases) {
        const double frame = 1000. / 60;
        sim.screen.round_trip(round_trip, 0);
        double now = 1000, idle = now, credit = 0, last_report = now;
        std::vector<std::optional<double>> arrivals;
        std::deque<std::pair<double, Report>> returning;
        std::vector<Outcome> outcomes;
        size_t next = 0;
        for (auto [seconds, demand, capacity] : phases) {
            Outcome outcome;
            auto cuts = sim.screen.progress().cuts;
            for (int left = std::lround(seconds * 60); left; --left) {
                now += frame;
                while (!returning.empty() && returning.front().first <= now) {
                    sim.feedback(returning.front().first, returning.front().second);
                    returning.pop_front();
                    if (!outcome.cut && sim.screen.progress().cuts > cuts)
                        outcome.cut = sim.target();
                }
                credit += min(demand, sim.target()) * frame * 125;
                auto bytes = size_t(credit), count = (bytes + 1199) / 1200;
                credit -= bytes;
                for (size_t i = 0; i < count; ++i) {
                    auto size = min(bytes, size_t(1200));
                    bytes -= size;
                    double at = now + i * 4. / count, wait = size / (capacity * 125);
                    sim.send(at, size);
                    idle = max(idle, at);
                    if (idle - at + wait > buffer) {
                        arrivals.push_back({});
                        ++outcome.lost;
                        continue;
                    }
                    idle += wait;
                    arrivals.push_back(idle + round_trip / 2);
                }
                auto arrived = [&](size_t id) { return arrivals[id] && *arrivals[id] <= now; };
                if (now - last_report < 50)
                    continue;
                auto newest = arrivals.size();
                while (newest > next && !arrived(newest - 1))
                    --newest;
                if (newest == next)
                    continue;
                Report report;
                for (; next < newest; ++next)
                    report.push_back({next, arrived(next) ? arrivals[next] : std::nullopt});
                returning.emplace_back(now + round_trip / 2, std::move(report));
                last_report = now;
            }
            outcome.target = sim.target();
            outcomes.push_back(outcome);
        }
        return outcomes;
    }
    static void shallow_link() {
        for (double buffer : {16., 300.}) {
            Simulation sim(4, 50);
            auto target = run_link(sim, 10, buffer, {{15, 50, 8}}).back().target;
            bool limited = sim.screen.state->shallow.has_value();
            require(limited == (buffer == 16), "The limit on bursts", limited);
            require(buffer > 16 || target <= 9, "The estimate on a short buffer", target);
        }
    }
    static void long_path() {
        Simulation steady(4, 60);
        auto target = run_link(steady, 107, 150, {{10, 12, 22}}).back().target;
        require(target <= 27, "The estimate at 12 Mb/s", target);
        // Whether the delay shows up one report before or after the buffer
        // overflows decides the loss of a single path.
        unsigned lost = 0;
        for (double round_trip : {95, 101, 107, 113, 119})
            for (double capacity : {18, 20, 21, 22, 23, 25}) {
                Simulation sim(4, 60);
                lost += run_link(sim, round_trip, 150, {{10, 12, capacity}, {5, 60, capacity}}).back().lost;
            }
        require(lost <= 30 * 32, "The loss over 30 paths", lost);
        Simulation growing(4, 60);
        target = run_link(growing, 107, 150, {{5, 12, 50}, {5, 45, 50}}).back().target;
        require(target >= 35, "The estimate at 45 Mb/s", target);
    }
    // The path slows down to 5 Mb/s while the screen is still. Whatever the screen
    // sent before, the first cut of the next motion follows what arrived since.
    static void cut_after_pause() {
        for (double before : {3., 20.})
            for (double pause : {.2, 5.}) {
                Simulation sim(4, 50);
                auto cut = run_link(sim, 40, 70, {{5, before, 50}, {pause, 0, 50}, {2, 50, 5}}).back().cut;
                require(cut >= .7 * 5 && cut <= .95 * 5, "The first cut after a pause", cut);
            }
    }
    // A radio that pauses for a moment shows up as one long round trip.
    static void distant_path() {
        Screen screen(20e6, 50e6);
        double now = 0;
        auto burst = [&](double round_trip) {
            screen.round_trip(round_trip, now += 500);
            return double(screen.pacing().burst_bytes);
        };
        for (double round_trip : {5, 60, 5, 60}) {
            const auto bytes = burst(round_trip);
            require(bytes == 262144, "The burst around one long round trip", bytes);
        }
        const auto bytes = burst(60);
        require(bytes == 12288, "The burst after two long round trips", bytes);
    }
};
} // namespace arc
int main() {
    using T = arc::ScreenTest;
    T::stalls();
    T::waking_link();
    T::quiet_screen();
    T::shallow_recovery();
    T::shallow_link();
    T::long_path();
    T::cut_after_pause();
    T::distant_path();
}
