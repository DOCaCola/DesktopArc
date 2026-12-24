// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <vector>

namespace arc::stats {
constexpr uint64_t elapsed(uint64_t start, uint64_t end) {
    return end > start ? end - start : 0;
}
struct ClockSample {
    uint64_t client_send_us, host_receive_us, host_send_us, client_receive_us;
    int64_t offset_us() const {
        auto a = int64_t(host_receive_us - client_send_us);
        auto b = int64_t(host_send_us - client_receive_us);
        // Divide toward zero, including negative offsets, without overflowing the sum.
        if ((a < 0) != (b < 0))
            return (a + b) / 2;
        return a / 2 + b / 2 + (a % 2 + b % 2) / 2;
    }
    uint64_t round_trip_us() const {
        return elapsed(elapsed(host_receive_us, host_send_us), elapsed(client_send_us, client_receive_us));
    }
};
template <class T> class Window {
  protected:
    std::deque<T> values;
    size_t capacity;

  public:
    explicit Window(size_t limit) : capacity(limit) {
        if (!capacity)
            throw std::invalid_argument("empty statistics window");
    }
    void push(T item) {
        if (values.size() == capacity)
            values.pop_front();
        values.push_back(item);
    }
    size_t size() const { return values.size(); }
    bool empty() const { return values.empty(); }
};
class ClockSync : public Window<ClockSample> {
  public:
    using Window::Window;
    std::optional<int64_t> offset_us() const {
        if (empty())
            return {};
        return std::ranges::min_element(values, {}, &ClockSample::round_trip_us)->offset_us();
    }
    std::optional<uint64_t> to_host_us(uint64_t client_us) const {
        auto offset = offset_us();
        if (!offset)
            return {};
        if (*offset < 0)
            return elapsed(0 - uint64_t(*offset), client_us);
        return client_us + std::min(uint64_t(*offset), UINT64_MAX - client_us);
    }
};
struct Percentiles {
    uint64_t p50, p95, p99, max;
    bool operator==(const Percentiles &) const = default;
};
class RollingWindow : public Window<uint64_t> {
  public:
    using Window::Window;
    uint64_t sum() const { return std::accumulate(values.begin(), values.end(), uint64_t{}); }
    Percentiles percentiles() const {
        if (empty())
            return {};
        std::vector<uint64_t> sorted(values.begin(), values.end());
        std::ranges::sort(sorted);
        auto at = [&](double fraction) { return sorted[std::lround((size() - 1) * fraction)]; };
        return {at(.50), at(.95), at(.99), sorted.back()};
    }
};
struct FrameTimeline {
    uint64_t capture_us{}, encode_start_us{}, encode_end_us{}, sent_us{}, received_us{}, decoded_us{},
        presented_us{};
    uint64_t encode_us() const { return elapsed(encode_start_us, encode_end_us); }
    uint64_t capture_to_send_us() const { return elapsed(capture_us, sent_us); }
    uint64_t capture_to_present_us() const { return elapsed(capture_us, presented_us); }
};
struct DisplayStats {
    RollingWindow encode_us, capture_to_send_us, capture_to_present_us, frame_bytes;
    explicit DisplayStats(size_t n)
        : encode_us(n), capture_to_send_us(n), capture_to_present_us(n), frame_bytes(n) {}
    void record_sent(const FrameTimeline &timeline, size_t bytes) {
        encode_us.push(timeline.encode_us());
        capture_to_send_us.push(timeline.capture_to_send_us());
        frame_bytes.push(bytes);
    }
    void record_presented(const FrameTimeline &timeline) {
        capture_to_present_us.push(timeline.capture_to_present_us());
    }
};
} // namespace arc::stats
