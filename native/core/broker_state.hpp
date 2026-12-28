// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "worker.pb.h"
#include "session.hpp"
#include <mutex>

namespace arc::host {
enum class BrokerStart { Startup, Changed };
struct BrokerStatus {
    enum Phase { Connecting, Connected, Waiting, Stopped } phase;
    Clock::time_point retry = Clock::time_point::max();
    std::string reason;
};

// One object per configuration. Only the service loop publishes state.
// Admin readers and the next transport generation share the same snapshot.
class BrokerState {
    mutable std::mutex mutex;
    BrokerStatus current{BrokerStatus::Connecting};
  public:
    using Mode = desktoparc::worker::v1::BrokerOpen::Mode;
    const std::string url, proxy, device_id;
    const bool names;
    const Mode mode;
    const bool port_mapping;
    BrokerState(std::string url, std::string proxy = {}, std::string device = {}, bool names = true,
                Mode mode = desktoparc::worker::v1::BrokerOpen::AUTOMATIC, bool mapping = false)
        : url(std::move(url)), proxy(std::move(proxy)), device_id(std::move(device)), names(names), mode(mode),
          port_mapping(mapping) {
        if (this->url.empty())
            current = {BrokerStatus::Stopped, Clock::time_point::max(), "Not enrolled."};
    }
    BrokerStatus status() const {
        std::lock_guard lock(mutex);
        return current;
    }
    void publish(BrokerStatus status) {
        std::lock_guard lock(mutex);
        current = std::move(status);
    }
};
} // namespace arc::host
