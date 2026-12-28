// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <atomic>
#include <chrono>

namespace arc::agent {
// Requests may arrive while the watch thread probes an adapter. Consume
// the edge before probing so a new one always schedules another snapshot.
class InventoryRefresh {
    using Clock = std::chrono::steady_clock;
    Clock::time_point retry = Clock::time_point::min();
    std::atomic<bool> requested = false;
  public:
    void request() { requested = true; }
    void poll(Clock::time_point now, auto publish) {
        if (now < retry || !requested.exchange(false))
            return;
        try {
            publish();
            retry = Clock::time_point::min();
        } catch (...) {
            retry = now + std::chrono::milliseconds(500);
            request();
            throw;
        }
    }
};
} // namespace arc::agent
