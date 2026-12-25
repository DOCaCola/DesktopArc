// SPDX-License-Identifier: MPL-2.0
#include "scene.hpp"
#include <numeric>
namespace arc::sim {
static Json distribution(std::vector<double> x) {
    std::sort(x.begin(), x.end());
    auto at = [&](double q) { return x.empty() ? 0. : x[std::lround((x.size() - 1) * q)]; };
    return {{"mean", std::accumulate(x.begin(), x.end(), 0.) / std::max<size_t>(1, x.size())},
            {"p50", at(.5)},
            {"p95", at(.95)},
            {"p99", at(.99)},
            {"max", at(1)}};
}
Json results(const Json &sender, const std::vector<Arrival> &frames) {
    auto phases = Json::array();
    auto &input = sender.at("phases");
    int64_t origin = input.at(0).at("start_us");
    for (size_t i = 0; i < input.size(); i++) {
        auto &p = input.at(i);
        int64_t first = p.at("start_us"), end = p.at("end_us");
        if (first <= 0 || end <= first || end - first > 60000000)
            throw std::invalid_argument("phase duration");
        double duration = double(end - first) / 1e6;
        bool motion = p.at("activity") != "idle";
        std::vector<Arrival> shown;
        std::vector<double> latency, ages, gaps;
        unsigned arrived = 0, freezes = 0;
        double frozen = 0, estimate = 0, target = 0;
        for (auto f : frames)
            if (f.phase == i) {
                arrived++;
                if (f.shown) {
                    shown.push_back(f);
                    latency.push_back(double(f.received - f.sent) / 1000);
                }
            }
        std::ranges::sort(shown, {}, &Arrival::received);
        if (motion) {
            size_t j = 0;
            auto since = first;
            for (int64_t at = first; at < end; at += 1000) {
                while (j < shown.size() && shown[j].received <= at)
                    since = std::max(since, shown[j++].sent);
                ages.push_back(double(at - since) / 1000);
            }
            // The waits for the first picture and after the last one count too.
            // Otherwise a freeze until the end of the phase would go unnoticed.
            auto previous = first;
            auto wait = [&](int64_t until) {
                auto gap = double(until - previous) / 1000;
                gaps.push_back(gap);
                if (gap >= 180) {
                    freezes++;
                    frozen += gap;
                }
                previous = until;
            };
            for (auto &frame : shown)
                if (frame.received < end)
                    wait(frame.received);
            wait(end);
        }
        unsigned samples = 0;
        for (auto &sec : sender.at("seconds")) {
            auto at = origin + sec.at("second").get<unsigned>() * 1000000LL;
            if (at >= first && at < end) {
                estimate += sec.at("estimate_kbps").get<double>();
                target += sec.at("target_kbps").get<double>();
                samples++;
            }
        }
        phases.push_back({{"name", p.at("name")},
                          {"activity", p.at("activity")},
                          {"seconds", duration},
                          {"frames_sent", p.at("frames")},
                          {"frames_arrived", arrived},
                          {"frames_shown", shown.size()},
                          {"shown_fps", shown.size() / duration},
                          {"sent_mbps", p.at("bytes").get<double>() * 8 / duration / 1e6},
                          {"keyframes", p.at("keyframes")},
                          {"keyframe_requests", p.at("keyframe_requests")},
                          {"largest_frame_kb", p.at("largest_frame").get<double>() / 1000},
                          {"paused_share", p.at("paused_ms").get<double>() / 1000 / duration},
                          {"mean_estimate_kbps", estimate / std::max(1u, samples)},
                          {"mean_target_kbps", target / std::max(1u, samples)},
                          {"latency_ms", distribution(latency)},
                          {"screen_age_ms", motion ? distribution(ages) : Json(nullptr)},
                          {"interval_ms", motion ? distribution(gaps) : Json(nullptr)},
                          {"freezes", freezes},
                          {"frozen_ms", frozen}});
    }
    return phases;
}
} // namespace arc::sim
