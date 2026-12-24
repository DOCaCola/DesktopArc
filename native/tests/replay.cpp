// SPDX-License-Identifier: MPL-2.0
// Based on the str0m 6fb25085 screen tests. See core/LICENSE-str0m.txt.
// Development oracle. Reads relative nanoseconds and recorded reference outputs.
#include "screen_model.hpp"
#include <iostream>
#include <vector>
#include <cmath>
#include <string>
#include <fstream>
#include <iomanip>
#include <stdexcept>
namespace arc {
struct ScreenTest {
    static void require(bool condition) {
        if (!condition)
            throw std::runtime_error("controller state mismatch");
    }
    static void delay_triggers() {
        for (unsigned flags = 1; flags <= 7; ++flags) {
            Screen screen;
            auto &state = *screen.state;
            bool trend = flags & 1, high = flags & 2, severe = flags & 4;
            state.queue.delay = high ? 100 : severe ? 80 : 30;
            state.queue.change = 1000;
            state.sent = 4e6;
            state.acked = state.fast = severe ? 1e6 : 4e6;
            if (trend) {
                state.trend.usage = Usage::Over;
                state.trend.crossing = 25;
                state.trend.crossing_threshold = 20;
            }
            state.delay_control(1000);
            auto cause = screen.sample(1000).delay;
            require(screen.cuts().delay == 1 && cause.trend_over == trend &&
                    cause.high_queue == high && cause.severe == severe);
            if (trend)
                require(cause.trend == 25 && cause.threshold == 20);
        }
    }
    static void recovery_after_idle() {
        for (auto recent : {false, true}) {
            Screen screen(3e6, 50e6);
            auto &state = *screen.state;
            state.idle_exit = 1000;
            state.acked = 200000;
            state.fast = recent ? 2100000 : 130000;
            state.sent = 1900000;
            state.queue.delay = 54;
            state.newest = 100;
            state.incoming.add(recent ? 40 : -150, 100, 1000, 10);
            state.incoming.add(100, 200, 12500, 10);
            state.received = 75;
            state.missing = 25;
            state.loss_control(1000);
            require(state.shallow && state.loss_target == 2625000);
            auto &cap = *state.shallow;
            require(cap.provisional_since.has_value() != recent);
            double prior = cap.delivered;
            auto burst = cap.burst;
            for (int i = 1; i <= 8; ++i) {
                state.newest += 50;
                state.incoming.add(state.newest, 200 + 50 * i, i == 8 ? 25000 : 12500, 10);
                state.loss_control(1000 + 50 * i);
                require(cap.delivered == (recent || i < 7 ? prior : 2000000));
                require(cap.burst == burst && cap.clean == 0);
            }
            require(!cap.provisional_since);
        }
    }
    // Just after a pause the long window still includes it. A cut then uses
    // the short window, which already covers the new burst.
    static void cut_after_idle() {
        for (auto [exit, delivered] : {std::pair{700., 2100000.}, {600., 1000000.}}) {
            for (auto lossy : {false, true}) {
                Screen screen(3e6, 50e6);
                auto &state = *screen.state;
                state.idle_exit = exit;
                state.sent = 2800000;
                state.acked = 1000000;
                state.fast = 2100000;
                if (lossy) {
                    state.queue.delay = 54;
                    state.received = 75;
                    state.missing = 25;
                    state.loss_control(1000);
                    require(state.loss_target == .875 * delivered && state.shallow->delivered == delivered);
                } else {
                    state.queue.delay = 100;
                    state.queue.change = 1000;
                    state.delay_control(1000);
                    require(state.delay_target == .8 * delivered);
                }
            }
        }
    }
    static void prepare(Screen &screen, const std::string &scenario, size_t updates) {
        auto &state = *screen.state;
        if (scenario == "a_deep_cut_climbs_back_while_delivery_keeps_up" && updates == 260) {
            state.delay_target = 4e6;
            state.target = 30e6;
            state.overused = true;
            state.rate = Rate::Decrease;
            state.cut = 6200;
            state.combine(6200);
            require(state.deep_rate == state.acked);
        }
        if (updates == 0 && scenario == "a_burst_on_a_slow_path_can_drain_during_recovery")
            state.shallow = Shallow{6144, 1.5e6, 1000};
        if (updates == 0 && scenario == "a_shallow_queue_recovers_only_when_more_traffic_gets_through")
            state.shallow = Shallow{4000, 4e6, 1000};
    }
    static void direct(const std::string &name) {
        if (name == "pacing_follows_the_estimator_state") {
            Screen screen(4e6, 50e6);
            auto &state = *screen.state;
            auto check = [&](double rate, size_t bytes) {
                auto p = screen.pacing();
                require(p.bps == rate && p.burst_bytes == bytes);
            };
            check(10e6, 262144);
            screen.round_trip(20, 0);
            check(10e6, 12288);
            state.overused = true;
            check(7e6, 12288);
            state.rate = Rate::Decrease;
            check(5e6, 24576);
            state.rate = Rate::Increase;
            state.shallow = Shallow{4000, 4e6, 0};
            check(5e6, 4000);
            state.shallow->burst = 2400;
            check(5e6, 3125);
        } else if (name == "moderate_loss_pauses_a_probe_while_delivery_keeps_up") {
            Screen screen(4e6, 20e6);
            auto &state = *screen.state;
            state.shallow = Shallow{4000, 4e6, 1000, 500};
            state.acked = 4e6;
            state.sent = 4.2e6;
            auto sample = [&](unsigned lost, double time, double expected) {
                state.received = 100 - lost;
                state.missing = lost;
                state.loss_control(time);
                require(state.shallow && state.shallow->clean == expected);
            };
            sample(3, 0, 500);
            sample(0, 150, 650);
            state.sent = 5e6;
            sample(3, 300, 0);
        } else
            throw std::runtime_error("unrecognized empty scenario");
    }
};
} // namespace arc
int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    arc::ScreenTest::delay_triggers();
    arc::ScreenTest::recovery_after_idle();
    arc::ScreenTest::cut_after_idle();
    std::ifstream input(argv[1]);
    std::unique_ptr<arc::Screen> screen;
    std::string name;
    std::vector<arc::Delivery> sent, records;
    size_t updates = 0, failures = 0, scenarios = 0, total = 0;
    bool mismatch = false;
    for (char op; input >> op;) {
        if (op == 'T') {
            input >> name;
            mismatch = false;
            updates = 0;
        } else if (op == 'N') {
            double initial, desired;
            input >> initial >> desired;
            screen = std::make_unique<arc::Screen>(initial * 1e6, desired * 1e6);
            sent.clear();
        } else if (op == 'R') {
            double rtt, now;
            input >> rtt >> now;
            screen->round_trip(rtt / 1e6, now / 1e6);
        } else if (op == 'S') {
            double ns;
            size_t bytes;
            input >> ns >> bytes;
            sent.push_back({sent.size(), ns / 1e6, bytes, {}});
            screen->sent(bytes, ns / 1e6);
        } else if (op == 'F') {
            double now, target, pace, burst;
            size_t n;
            input >> now >> target >> pace >> burst >> n;
            records.clear();
            for (size_t j = 0; j < n; j++) {
                size_t id;
                int64_t arrival;
                input >> id >> arrival;
                auto d = sent.at(id);
                if (arrival >= 0)
                    d.arrival_ms = arrival / 1e6;
                records.push_back(d);
            }
            arc::ScreenTest::prepare(*screen, name, updates);
            screen->update(records, now / 1e6);
            auto actual = screen->pacing();
            if (!mismatch && (std::abs(screen->estimate() - target) > 1 || std::abs(actual.bps - pace) > 1 ||
                              std::abs(double(actual.burst_bytes) - burst) > 1)) {
                mismatch = true;
                failures++;
                std::cerr << std::setprecision(12) << name << " #" << updates << " expected " << target << ' '
                          << pace << ' ' << burst << " actual " << screen->estimate() << ' ' << actual.bps
                          << ' ' << actual.burst_bytes << '\n';
            }
            updates++;
        } else if (op == 'E') {
            if (!updates)
                arc::ScreenTest::direct(name);
            scenarios++;
            total += updates;
            std::cout << name << " " << updates << " "
                      << (mismatch  ? "mismatch"
                          : updates ? "matched"
                                    : "direct assertions")
                      << '\n';
        } else
            return 2;
        if (!input)
            throw std::runtime_error("invalid trace");
    }
    return failures || scenarios != 29 || total != 14284;
}
