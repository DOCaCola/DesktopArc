// SPDX-License-Identifier: MPL-2.0
#include "endpoints.hpp"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <system_error>
#include <utility>

namespace arc::console {
namespace pb = desktoparc::v1;
pb::AudioEndpoints AudioDevices::select(const std::optional<std::string> &configured) const {
    pb::AudioEndpoints list;
    for (auto &device : render) {
        const auto &name = device.interface_name;
        auto pair = std::ranges::find(capture, name, &AudioDevice::interface_name);
        bool paired = !name.empty() && pair != capture.end();
        bool cable = configured ? device.id == *configured
                                : paired && (name.starts_with("VB-Audio Virtual Cable") ||
                                             name.starts_with("VB-Audio Cable "));
        if (cable && !list.has_microphone_cable()) {
            auto selected = list.mutable_microphone_cable();
            selected->set_render_id(device.id);
            selected->set_render_name(device.name);
            if (paired)
                selected->set_capture_name(pair->name);
        } else {
            auto output = list.add_endpoints();
            output->set_id(device.id);
            output->set_name(device.name);
            output->set_is_default(device.id == default_render);
        }
    }
    return list;
}
EndpointMonitor::EndpointMonitor(std::optional<std::string> configured,
                                 std::function<AudioDevices()> enumerate,
                                 std::function<void(pb::AgentEvent)> publish,
                                 std::function<void(std::exception_ptr)> report)
    : configured(std::move(configured)), enumerate(std::move(enumerate)), publish(std::move(publish)),
      report(std::move(report)) {}

void EndpointMonitor::refresh() {
    pb::AgentEvent event;
    auto list = event.mutable_audio_endpoints();
    try {
        *list = enumerate().select(configured);
    } catch (const std::system_error &) {
        // An unavailable device inventory invalidates the previous cable.
        report(std::current_exception());
    }
    auto snapshot = list->SerializeAsString();
    if (last == snapshot)
        return;
    publish(std::move(event));
    last = std::move(snapshot);
}
void EndpointMonitor::run(std::stop_token stop) {
    std::mutex mutex;
    std::condition_variable_any changed;
    std::unique_lock lock(mutex);
    while (!stop.stop_requested()) {
        refresh();
        changed.wait_for(lock, stop, std::chrono::seconds(2), [] { return false; });
    }
}
} // namespace arc::console
