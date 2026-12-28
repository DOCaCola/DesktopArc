// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "sessions.hpp"
#include "temp.hpp"
#include <fstream>
#include <iostream>

namespace virtual_test {
using namespace arc::host;
using namespace std::chrono_literals;
inline void check(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
struct Commands final : AgentCommands {
    std::vector<pb::AgentCommand> sent;
    bool enqueue(pb::AgentCommand command) noexcept override {
        sent.push_back(std::move(command));
        return true;
    }
    const auto &last() const { return sent.at(sent.size() - 1); }
    int starts() const { return int(std::ranges::count_if(sent, &pb::AgentCommand::has_start_stream)); }
};
struct Device final : VirtualDevice {
    std::filesystem::path journal;
    std::wstring name = L"test";
    int starts = 0, stops = 0;
    bool fail = false, enabled = false;
    bool disabled() const override { return !enabled; }
    explicit Device(std::filesystem::path file) : journal(std::move(file)) {}
    const std::wstring &instance_id() const override { return name; }
    void start(const arc::display::VirtualCatalog &) override {
        check(exists(journal), "driver before save");
        ++starts;
        enabled = true;
        if (fail)
            throw std::runtime_error("driver failure");
    }
    void stop() override { ++stops; enabled = false; }
};
inline pb::ControlMessage request(unsigned width = 1920, bool fit = false) {
    pb::ControlMessage message;
    auto change = message.mutable_display_request();
    change->set_mode(pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY);
    change->set_sizing(pb::VIRTUAL_DISPLAY_SIZING_FIXED);
    change->set_fit_running_modes(fit);
    auto screen = change->add_virtual_displays();
    screen->set_width_px(width);
    screen->set_height_px(width * 9 / 16);
    screen->set_refresh_mhz(60000);
    for (auto size : {1280u, 1600u}) {
        auto anticipated = change->add_anticipated_sizes();
        *anticipated = *screen;
        anticipated->set_width_px(size);
        anticipated->set_height_px(size * 9 / 16);
    }
    return message;
}
struct Fixture {
    arc::test::Temp temp;
    std::filesystem::path journal = temp.root / "display-restore.json";
    std::shared_ptr<Device> device = std::make_shared<Device>(journal);
    Sessions sessions;
    std::shared_ptr<Commands> agent = std::make_shared<Commands>();
    pb::AgentReady ready;
    SignedIn viewer{};
    explicit Fixture(bool allow = true, bool leftover = false, bool orphan = false)
        : sessions([&] { HostConfig config; config.keep_virtual_displays = allow; return config; }(),
                   temp.root, [this] { return device; }) {
        auto codec = viewer.client_hello.add_codecs();
        codec->set_codec(pb::CODEC_H264);
        codec->set_chroma(pb::CHROMA_FORMAT_420);
        codec->set_bit_depth(8);
        device->enabled = orphan;
        if (leftover)
            std::ofstream(journal) << "original";
        sessions.console_changed(agent, ready);
        sessions.action(1, viewer);
    }
    void monitor(unsigned width, bool virt, std::string app = {}) {
        ready.Clear();
        ready.set_full_screen_app(std::move(app));
        *ready.add_encoders() = viewer.client_hello.codecs(0);
        auto display = ready.add_monitors();
        display->set_device_name(virt ? "virtual" : "physical");
        display->set_is_virtual(virt);
        display->set_primary(true);
        display->set_width_px(width);
        display->set_height_px(width * 9 / 16);
        display->set_refresh_mhz(60000);
        sessions.console_changed(agent, ready);
    }
    void begin(bool keep = false) {
        pb::ControlMessage settings;
        settings.mutable_stream_settings();
        auto reply = sessions.dispatch(1, settings);
        auto &offer = reply.messages.at(0).display_offer();
        check(offer.modes_size() == 1 && offer.modes(0) == pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY, "headless offer");
        auto message = request();
        message.mutable_display_request()->set_keep_after_disconnect(keep);
        check(sessions.dispatch(1, message).messages.empty(), "save requested");
        check(agent->last().has_save_topology() && device->starts == 0, "save comes first");
    }
    void saved() {
        std::ofstream(journal) << "original";
        pb::AgentEvent done;
        done.set_topology_saved(true);
        sessions.topology_event(done);
    }
    void applied(unsigned width) {
        monitor(width, true);
        pb::AgentEvent result;
        auto applied = result.mutable_topology_applied();
        *applied->mutable_monitors() = ready.monitors();
        auto target = applied->add_targets();
        target->set_device_name("virtual");
        target->set_width_px(width);
        target->set_height_px(width * 9 / 16);
        sessions.topology_event(result);
    }
    void running(bool keep = false) {
        begin(keep);
        saved();
        check(agent->last().has_apply_topology() && device->starts == 1, "apply after driver");
        applied(1920);
        auto selection = sessions.resume(1).reselect;
        check(selection && selection->host_monitor_indexes().empty() &&
              selection->mode() == pb::DISPLAY_MODE_VIRTUAL_DISPLAYS_ONLY,
              "keep resolved monitor indexes out of the virtual request");
        auto start = sessions.reselect(1);
        check(start.media && start.stream_id && agent->starts() == 1, "start virtual stream");
    }
    void restored(bool ok = true) {
        pb::AgentEvent event;
        event.set_topology_restored(ok);
        sessions.topology_event(event);
        check(exists(journal) != ok && device->stops, "restore journal lifetime");
    }
};
} // namespace virtual_test
