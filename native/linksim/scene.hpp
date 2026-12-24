// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include <nlohmann/json.hpp>
#include <cmath>
#include <numbers>
#include <utility>
#include <cstring>
#include <cstdio>
#include "random.hpp"
#include <vector>

namespace arc::sim {
using Json = nlohmann::json;
using namespace std::chrono_literals;
inline int64_t unix_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
struct Phase {
    std::string name, activity;
    int seconds;
};
inline std::vector<Phase> scene(std::string_view name) {
    if (name == "standard")
        return {{"idle", "idle", 8},
                {"scroll", "scroll", 12},
                {"still after scrolling", "idle", 6},
                {"video", "video", 12},
                {"still after video", "idle", 4}};
    if (name == "scroll" || name == "video")
        return {{"idle", "idle", 4}, {std::string(name), std::string(name), 30}, {"still", "idle", 4}};
    if (name == "desktop")
        return {{"idle", "idle", 8},           {"scroll", "scroll", 2},   {"work", "work", 15},
                {"scroll again", "scroll", 2}, {"more work", "work", 15}, {"last scroll", "scroll", 2},
                {"still", "idle", 4}};
    throw std::invalid_argument("unknown scene");
}
struct Frame {
    bool key;
    size_t bytes;
};
class Encoder {
    SceneRandom rng;
    bool pending = false, still = true;
    double detail = 0;
    std::optional<Clock::time_point> last;
    double noise(double sigma) {
        auto uniform = [&]() { return double(rng() >> 11) * 0x1p-53; };
        auto u = std::max(uniform(), std::numeric_limits<double>::min());
        return std::exp(sigma * std::sqrt(-2 * std::log(u)) * std::cos(2 * std::numbers::pi * uniform()) -
                        sigma * sigma / 2);
    }

  public:
    bool key = true;
    explicit Encoder(uint64_t seed) : rng(seed) {}
    std::optional<Frame> tick(std::string_view activity, int tick, unsigned target, Clock::time_point now,
                              bool &paused, const auto &fits) {
        bool change = activity == "idle" ? tick % 30 == 0 : activity == "work" ? tick % 4 == 0 : true;
        if (paused) {
            if (change)
                pending = still = true;
            return {};
        }
        change |= pending;
        double budget = target * 125.0 / 60, bytes;
        if (key) {
            bytes = std::clamp(budget * 10, 200000., 300000.) * noise(.15);
            detail = 0;
        } else if (change && activity == "work") {
            detail = std::max(detail, 4000.);
            bytes = tick % 120 == 0 ? 60000 * noise(.3) : 4000 * noise(.8);
        } else if (change && activity != "idle") {
            auto motion = budget * noise(.4);
            bytes = std::min(300000., std::max(motion, 30000 * noise(activity == "scroll" ? .9 : .5)) *
                                          (still ? 3 : 1));
            detail = 60000;
        } else if (change) {
            bytes = 1500 * noise(.3);
            detail = std::max(detail, 4000.);
        } else if (last && now - *last >= 250ms && detail > 0) {
            bytes = std::min(budget * 16, detail);
            detail = 0;
        } else
            return {};
        // One H.264 slice with a four-byte start code. Decide admission
        // before producing the payload or consuming a keyframe request.
        if (!fits(std::max(size_t(bytes), size_t(6)) - 4)) {
            paused = pending = still = true;
            return {};
        }
        pending = false;
        still = activity == "idle" || activity == "work";
        last = now;
        return Frame{std::exchange(key, false), size_t(bytes)};
    }
};
inline std::vector<std::byte> payload(Frame frame, unsigned id, unsigned phase, int64_t sent) {
    char label[48];
    int n =
        std::snprintf(label, sizeof label, "ALS %08x %02x %016llx ;", id, phase, (unsigned long long)sent);
    std::vector<std::byte> data(std::max(frame.bytes, size_t(n + 6)), std::byte{0x55});
    std::fill_n(data.begin(), 3, std::byte{0});
    data[3] = std::byte{1};
    data[4] = frame.key ? std::byte{0x65} : std::byte{0x41};
    data[5] = std::byte{0x80}; // first_mb_in_slice = 0 for the synthetic single slice.
    std::memcpy(data.data() + 6, label, n);
    return data;
}
struct Arrival {
    unsigned phase;
    int64_t sent, received;
    bool shown;
};
Json results(const Json &sender, const std::vector<Arrival> &frames);
} // namespace arc::sim
