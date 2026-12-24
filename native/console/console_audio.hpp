// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "endpoints.hpp"
#include "microphone.hpp"
#include "sound.hpp"

#ifdef _WIN32
namespace arc::ipc {
class AgentLink;
}
#endif

namespace arc::console {
// One connection to the service. Run monitor on the device thread, dispatch
// on the command reader and join both before destroying the connection.
class ConsoleAudio {
    using Publish = std::function<void(desktoparc::v1::AgentEvent)>;
    using Report = std::function<void(std::exception_ptr)>;
    std::mutex mutex;
    std::string cable;
    Microphone microphone;
    HostSound sound;
    EndpointMonitor monitor;
    void update(const desktoparc::v1::AudioEndpoints &);

  public:
    ConsoleAudio(std::optional<std::string> configured, std::function<AudioDevices()> enumerate,
                 OpenCable, CaptureSound, SoundOutput, Publish, Report);
#ifdef _WIN32
    ConsoleAudio(ipc::AgentLink &, std::optional<std::string> configured, Publish, Report);
#endif
    void run(std::stop_token stop) { monitor.run(stop); }
    void refresh() { monitor.refresh(); }
    bool dispatch(const desktoparc::v1::AgentCommand &);
};
} // namespace arc::console
