// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "desktoparc.pb.h"
#include <exception>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace arc::console {
struct AudioDevice {
    std::string id, name, interface_name;
};
struct AudioDevices {
    std::vector<AudioDevice> render, capture;
    std::optional<std::string> default_render;
    desktoparc::v1::AudioEndpoints select(const std::optional<std::string> &configured) const;
};
#ifdef _WIN32
AudioDevices audio_devices();
#endif

// The caller owns a single console launch and a serialized event writer.
class EndpointMonitor {
    std::optional<std::string> configured, last;
    std::function<AudioDevices()> enumerate;
    std::function<void(desktoparc::v1::AgentEvent)> publish;
    std::function<void(std::exception_ptr)> report;

  public:
    EndpointMonitor(std::optional<std::string> configured, std::function<AudioDevices()> enumerate,
                    std::function<void(desktoparc::v1::AgentEvent)> publish,
                    std::function<void(std::exception_ptr)> report);
    void refresh();
    void run(std::stop_token);
};
} // namespace arc::console
