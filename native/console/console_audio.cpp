// SPDX-License-Identifier: MPL-2.0
#include "console_audio.hpp"
#include <utility>
#ifdef _WIN32
#include "agent.hpp"
#endif

namespace arc::console {
namespace pb = desktoparc::v1;
ConsoleAudio::ConsoleAudio(std::optional<std::string> configured, std::function<AudioDevices()> enumerate,
                           OpenCable open, CaptureSound capture, SoundOutput output, Publish publish,
                           Report report)
    : microphone(std::move(open), report), sound(std::move(capture), std::move(output), report),
      monitor(std::move(configured), std::move(enumerate),
              [this, publish = std::move(publish)](pb::AgentEvent event) {
                  update(event.audio_endpoints());
                  publish(std::move(event));
              },
              std::move(report)) {}

#ifdef _WIN32
ConsoleAudio::ConsoleAudio(ipc::AgentLink &link, std::optional<std::string> configured, Publish publish,
                           Report report)
    : ConsoleAudio(std::move(configured), audio_devices, open_cable, capture_sound,
                   {[&link](auto &frame) { return link.push(frame); }, ipc::now_micros},
                   std::move(publish), std::move(report)) {}
#endif

void ConsoleAudio::update(const pb::AudioEndpoints &list) {
    {
        std::lock_guard lock(mutex);
        if (cable != list.microphone_cable().render_id()) {
            microphone.stop();
            cable = list.microphone_cable().render_id();
        }
    }
    sound.endpoints(list);
}

bool ConsoleAudio::dispatch(const pb::AgentCommand &command) {
    if (sound.dispatch(command))
        return true;
    std::lock_guard lock(mutex);
    // A grant can be in flight when discovery withdraws a cable. The
    // service will revoke it when the corresponding event arrives.
    if (command.has_start_microphone() && command.start_microphone().endpoint_id() != cable)
        return true;
    return microphone.dispatch(command);
}
} // namespace arc::console
