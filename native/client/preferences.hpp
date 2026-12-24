// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session_wake.hpp"
#include <atomic>
#include <memory>
#include <set>
#include <span>
#include <vector>

namespace arc::client {
// One current snapshot per handle. A new connection always reads it after
// sign-in. The session worker coalesces changes while the channel is busy.
class Preferences {
  public:
    struct Snapshot {
        desktoparc::v1::StreamSettings settings;
        uint32_t sync_ms = 0;
        bool low_latency = false;
    };

  private:
    std::mutex mutex;
    std::weak_ptr<SessionWake> wake;
    Snapshot current;
    std::atomic_bool dirty{false};
    std::atomic_bool microphone_on{false};
    std::set<uint32_t> offered;
    bool host_mode = false, running_virtual = false;
    uint32_t virtual_count = 0;
    desktoparc::v1::DisplayRequest selected;
    void select(desktoparc::v1::DisplayRequest value);
    void monitors(const google::protobuf::RepeatedPtrField<desktoparc::v1::HostMonitor> &);
    std::atomic_bool display_change{false};

    void changed() {
        dirty.store(true, std::memory_order_release);
        if (auto worker = wake.lock())
            worker->notify();
    }

  public:
    Preferences() {
        current.settings.set_bandwidth_mode(desktoparc::v1::BANDWIDTH_MODE_AUTOMATIC);
        current.settings.set_quality(desktoparc::v1::QUALITY_PREFERENCE_BALANCED);
        current.settings.set_audio_enabled(true);
    }
    void attach(const std::shared_ptr<SessionWake> &target) {
        std::lock_guard lock(mutex);
        wake = target;
    }
    void video(desktoparc::v1::BandwidthMode mode, uint32_t kbps, desktoparc::v1::QualityPreference quality,
               uint32_t frame_rate) {
        std::lock_guard lock(mutex);
        current.settings.set_bandwidth_mode(mode);
        current.settings.set_bandwidth_kbps(kbps);
        current.settings.set_quality(quality);
        current.settings.set_frame_rate_limit(frame_rate);
        changed();
    }
    void sound(bool enabled, bool high_quality, std::string endpoint, uint32_t sync_ms, bool low_latency) {
        std::lock_guard lock(mutex);
        current.settings.set_audio_enabled(enabled);
        current.settings.set_high_audio_quality(high_quality);
        current.settings.set_audio_endpoint_id(std::move(endpoint));
        current.sync_ms = sync_ms;
        current.low_latency = low_latency;
        changed();
    }
    void offer(const desktoparc::v1::DisplayOffer &);
    void layout(const desktoparc::v1::DisplayStatus &);
    bool displays(std::span<const uint32_t> ids);
    bool virtual_displays(desktoparc::v1::DisplayRequest);
    bool displays_pending() const { return display_change.load(std::memory_order_acquire); }
    desktoparc::v1::DisplayRequest take_displays(bool initial);
    // Microphone consent is independent of host sound and StreamSettings.
    void microphone(bool enabled) {
        std::lock_guard lock(mutex);
        microphone_on.store(enabled, std::memory_order_release);
        if (auto worker = wake.lock())
            worker->notify();
    }
    bool microphone() const { return microphone_on.load(std::memory_order_acquire); }
    bool pending() const { return dirty.load(std::memory_order_acquire); }
    Snapshot take() {
        std::lock_guard lock(mutex);
        dirty.store(false, std::memory_order_relaxed);
        return current;
    }
};
} // namespace arc::client
