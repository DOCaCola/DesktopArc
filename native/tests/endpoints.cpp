// SPDX-License-Identifier: MPL-2.0
#include "endpoints.hpp"
#include <iostream>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace {
using namespace arc::console;
namespace pb = desktoparc::v1;
void require(bool ok) {
    if (!ok)
        throw std::runtime_error("audio endpoint contract");
}
void select() {
    AudioDevices devices;
    auto empty = devices.select({});
    require(empty.endpoints().empty() && !empty.has_microphone_cable());
    devices.render = {{"speaker", "Speakers", "Audio"}, {"line", "Input", "VB-Audio Virtual Cable"},
                      {"custom", "Custom", "Other"}, {"second", "Input B", "VB-Audio Cable B"}};
    devices.capture = {{"capture", "Output", "VB-Audio Virtual Cable"},
                       {"mic", "Mic", "Audio"}, {"b", "Output B", "VB-Audio Cable B"}};
    devices.default_render = "speaker";
    auto list = devices.select({});
    require(list.endpoints_size() == 3 && list.endpoints(0).id() == "speaker" &&
            list.endpoints(0).is_default() && !list.endpoints(1).is_default() &&
            list.endpoints(2).id() == "second" && list.microphone_cable().render_id() == "line" &&
            list.microphone_cable().render_name() == "Input" && list.microphone_cable().capture_name() == "Output");
    devices.capture.erase(devices.capture.begin());
    require(devices.select({}).microphone_cable().render_id() == "second");
    auto configured = devices.select("custom");
    require(configured.microphone_cable().render_id() == "custom" &&
            configured.microphone_cable().capture_name().empty());
    require(!devices.select("missing").has_microphone_cable());
    configured = devices.select("speaker");
    require(configured.microphone_cable().capture_name() == "Mic");
    for (auto &item : configured.endpoints())
        require(!item.is_default() && item.id() != "speaker");
    devices.capture.clear();
    require(!devices.select({}).has_microphone_cable());
}
void monitor() {
    AudioDevices devices;
    bool broken = false;
    unsigned failures = 0;
    std::vector<pb::AgentEvent> events;
    std::stop_source stop;
    EndpointMonitor listener({}, [&] {
        if (broken)
            throw std::system_error(std::make_error_code(std::errc::no_such_device));
        return devices;
    }, [&](pb::AgentEvent event) {
        events.push_back(std::move(event));
        if (events.size() == 6)
            stop.request_stop();
    }, [&](std::exception_ptr) { ++failures; });
    listener.refresh();
    listener.refresh();
    require(events.size() == 1 && events[0].has_audio_endpoints());
    devices.render.push_back({"out", "Headphones", "USB"});
    listener.refresh();
    devices.default_render = "out";
    listener.refresh();
    devices.render[0].name = "Headset";
    listener.refresh();
    listener.refresh();
    require(events.size() == 4 && events[2].audio_endpoints().endpoints(0).is_default() &&
            events[3].audio_endpoints().endpoints(0).name() == "Headset");
    broken = true;
    listener.refresh();
    require(events.size() == 5 && events.back().audio_endpoints().endpoints_size() == 0 && failures == 1);
    broken = false;
    listener.run(stop.get_token());
    require(events.size() == 6 && events.back().audio_endpoints().endpoints_size() == 1);
}
} // namespace

int main() try {
    select();
    monitor();
#ifdef _WIN32
    // Enumerate the interactive machine without opening an audio stream.
    auto snapshot = arc::console::audio_devices().select({});
    for (auto &item : snapshot.endpoints())
        require(!item.id().empty() && item.id() != snapshot.microphone_cable().render_id());
#endif
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
