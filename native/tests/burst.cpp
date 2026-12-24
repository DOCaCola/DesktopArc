// SPDX-License-Identifier: MPL-2.0
#include "burst.hpp"
#include <stdexcept>

int main() {
    using namespace std::chrono_literals;
    arc::sim::FixedOutages cuts;
    auto origin_time = std::chrono::steady_clock::time_point{} + 12s;
    if (cuts.observe(origin_time - 10s, 121).drop || cuts.observe(origin_time, 127).drop)
        throw std::runtime_error("outage clock origin");
    for (auto start : {10s, 16s, 28s, 34s}) {
        auto at = origin_time + start;
        if (cuts.observe(at - 1us, 127).drop || !cuts.observe(at, 121).drop ||
            !cuts.observe(at + 200ms, -1).drop || !cuts.observe(at + 500ms - 1us, 127).drop)
            throw std::runtime_error("downlink outage interval");
        auto end = cuts.observe(at + 500ms, 127);
        if (end.drop || !end.completed || end.completed->total != 3 || end.completed->primary != 1 ||
            end.completed->repair != 1 || end.completed->first_us != start.count() * 1000000 ||
            end.completed->last_us != end.elapsed_us - 1 || cuts.observe(at + 501ms, 127).completed)
            throw std::runtime_error("downlink outage evidence");
    }
    arc::sim::FixedOutages sparse;
    sparse.observe(origin_time, 127);
    sparse.observe(origin_time + 10s, 127);
    auto next = sparse.observe(origin_time + 16s, 127);
    if (!next.drop || !next.completed || next.completed->total != 1)
        throw std::runtime_error("distinct outages across a silent period");
    arc::sim::BurstLoss loss;
    constexpr uint32_t origin = 0xffff0000u;
    unsigned burst = 0, frame = 0;
    // Include a wrap and vary the number of skipped ticks. Three packets
    // per frame forces the longer loss runs across frame boundaries.
    for (unsigned second = 0; second < 42; ++second) {
        bool start = (second >= 9 && second <= 18 && second % 3 == 0) ||
                     (second >= 27 && second <= 36 && second % 3 == 0);
        unsigned length = start ? (2u << (burst % 4)) : 0;
        for (unsigned packet = 0; packet < 18; ++packet) {
            uint32_t ticks = second * 90000 + (packet / 3) * 1500;
            auto event = loss.primary(origin + ticks);
            if (bool(event) != (packet < length) ||
                (event && (event->index != burst || event->frame != frame || event->ticks != ticks)))
                throw std::runtime_error("primary packet burst schedule");
            if (packet % 3 == 2)
                ++frame;
        }
        if (start)
            ++burst;
    }
}
