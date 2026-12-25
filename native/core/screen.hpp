// SPDX-License-Identifier: MPL-2.0
// Adapted from str0m 6fb25085, src/bwe/screen.rs. See LICENSE-str0m.txt.
#pragma once
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace arc {
// Packet times are milliseconds on independent monotonic timelines. Only deltas
// across send and receive clocks contribute to the queue estimate.
struct Delivery {
    uint64_t id;
    double sent_ms;
    size_t bytes;
    std::optional<double> arrival_ms;
};
struct DelayCut {
    double trend = 0, threshold = 0;
    bool trend_over = false, high_queue = false, severe = false;
};
struct RateSample {
    double now, idle_exit, sent, acked, fast, delivered, queue;
    DelayCut delay{};
};
struct RateCuts {
    uint64_t loss = 0, delay = 0;
};
// The estimate in bits per second, and totals since the start in bytes
struct VideoProgress {
    double estimate = 0;
    uint64_t sent = 0, delivered = 0;
    uint64_t cuts = 0;
};
struct Pace {
    double bps;
    size_t burst_bytes;
};
class Screen {
    friend struct ScreenTest;
    struct State;
    std::unique_ptr<State> state;

  public:
    explicit Screen(double initial_bps = 5e6, double desired_bps = 50e6);
    ~Screen();
    void desired(double bps);
    void sent(size_t bytes, double now_ms);
    void round_trip(double rtt_ms, double now_ms);
    void update(std::span<const Delivery> records, double now_ms);
    double estimate() const;
    VideoProgress progress() const;
    Pace pacing() const;
    RateCuts cuts() const;
    RateSample sample(double now_ms) const;
    double loss_rate() const;
    // How long packets wait on the path in milliseconds, at the last report and
    // averaged over about a second.
    double queueing() const;
    double standing_queue() const;
    // In milliseconds, zero before the first measurement.
    double least_round_trip() const;
};
} // namespace arc
