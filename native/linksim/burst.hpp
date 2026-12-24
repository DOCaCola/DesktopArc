// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>

namespace arc::sim {
// One primary RTP stream. Match the media clock even when the pacer sends
// late or capture skips ticks. Retransmissions never advance this schedule.
class BurstLoss {
    static constexpr std::array seconds{9u, 12u, 15u, 18u, 27u, 30u, 33u, 36u};
    std::optional<uint32_t> origin;
    uint32_t previous = 0;
    unsigned frame = 0, index = 0, dropped = 0;

  public:
    struct Drop {
        unsigned index, frame;
        uint32_t ticks;
    };
    std::optional<Drop> primary(uint32_t timestamp) {
        if (index == seconds.size())
            return {};
        if (!origin)
            origin = timestamp;
        else if (timestamp != previous)
            ++frame;
        previous = timestamp;
        uint32_t elapsed = timestamp - *origin;
        if (elapsed < seconds[index] * 90000)
            return {};
        Drop event{index, frame, elapsed};
        if (++dropped == (2u << (index % 4))) {
            ++index;
            dropped = 0;
        }
        return event;
    }
};
// Downlink cuts use elapsed time from the first primary video packet.
// RTX, RTCP and other traffic share the outage, even during a video pause.
class FixedOutages {
    using Clock = std::chrono::steady_clock;
    using Micros = std::chrono::microseconds;
    static constexpr std::array starts{10, 16, 28, 34};
    std::optional<Clock::time_point> origin;

  public:
    struct Window {
        int64_t first_us, last_us;
        unsigned total, primary, repair;
    };
    struct Decision {
        bool drop;
        int64_t elapsed_us;
        std::optional<Window> completed;
    };

  private:
    std::optional<Window> active;
    int64_t end_us = 0;

  public:
    Decision observe(Clock::time_point now, int payload_type) {
        if (!origin) {
            if (payload_type != 127)
                return {false, 0, {}};
            origin = now;
        }
        auto elapsed = std::chrono::duration_cast<Micros>(now - *origin).count();
        Decision decision{false, elapsed, {}};
        if (active && elapsed >= end_us) {
            decision.completed = active;
            active.reset();
        }
        for (auto second : starts) {
            int64_t start = second * 1000000;
            if (elapsed < start || elapsed >= start + 500000)
                continue;
            if (!active) {
                end_us = start + 500000;
                active = Window{elapsed, elapsed, 0, 0, 0};
            }
            active->last_us = elapsed;
            ++active->total;
            active->primary += payload_type == 127;
            active->repair += payload_type == 121;
            decision.drop = true;
            break;
        }
        return decision;
    }
};
} // namespace arc::sim
