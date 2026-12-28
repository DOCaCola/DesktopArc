// SPDX-License-Identifier: MPL-2.0
#include "gamepad_host.hpp"
#include "log.hpp"
#include "temp.hpp"
#include <source_location>
#include <system_error>
#include <utility>

namespace {
using namespace arc::host;
using namespace std::chrono_literals;
namespace pb = desktoparc::v1;
void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("gamepad assertion at line " + std::to_string(where.line()));
}
struct Device final : VirtualGamepad {
    std::vector<XboxReport> &sent;
    explicit Device(std::vector<XboxReport> &reports) : sent(reports) {}
    void submit(const XboxReport &report) override { sent.push_back(report); }
};
void mapping() {
    constexpr uint16_t buttons[]{0x1000, 0x2000, 0x4000, 0x8000, 0x0020, 0x0400, 0x0010, 0x0040,
                                 0x0080, 0x0100, 0x0200, 0x0001, 0x0002, 0x0004, 0x0008};
    pb::GamepadState state;
    for (size_t i = 0; i < std::size(buttons); ++i) {
        state.set_buttons(1u << i);
        check(xbox_report(state).buttons == buttons[i]);
    }
    state.set_buttons(0xffff8000);
    state.set_left_trigger(65536);
    state.set_right_trigger(32768);
    state.set_left_x(-40000);
    state.set_left_y(40000);
    state.set_right_x(-1);
    state.set_right_y(1);
    check(xbox_report(state) == XboxReport{0, 255, 128, -32768, 32767, -1, 1});
}
void lifecycle() {
    std::vector<XboxReport> sent;
    std::vector<Motors> callbacks;
    unsigned wakes = 0;
    GamepadFactory factory = [&](Motors notify) {
        callbacks.push_back(std::move(notify));
        return std::make_unique<Device>(sent);
    };
    HostGamepads pads;
    auto attach = [&] { check(pads.attach(3, factory, [&] { ++wakes; }).attached()); };
    attach();
    check(sent == std::vector{XboxReport{}});
    pb::GamepadState state;
    state.set_index(3);
    state.set_sequence(UINT32_MAX);
    check(!pads.apply(state));
    state.set_buttons(1);
    check(!pads.apply(state));
    state.set_sequence(0);
    check(pads.apply(state));
    state.set_sequence(1);
    check(!pads.apply(state));
    state.set_buttons(0);
    state.set_sequence(0);
    check(!pads.apply(state) && sent.size() == 2);
    auto now = arc::Clock::time_point{};
    std::vector<pb::GamepadFeedback> feedback;
    auto poll = [&](auto time) {
        return pads.poll(time, [&](const pb::GamepadMessage &msg) { feedback.push_back(msg.feedback()); });
    };
    callbacks[0](1, 2);
    callbacks[0](51, 255);
    check(wakes == 1 && poll(now) == now + 100ms);
    check(feedback.size() == 1 && feedback.back().index() == 3 && feedback.back().low_frequency() == 13107 &&
          feedback.back().high_frequency() == 65535 && feedback.back().sequence() == 1);
    check(poll(now + 99ms) == now + 100ms && feedback.size() == 1);
    check(poll(now + 100ms) == now + 200ms && feedback.size() == 2 && feedback.back().sequence() == 2);
    callbacks[0](0, 0);
    check(poll(now + 101ms) == arc::Clock::time_point::max() && !feedback.back().low_frequency() &&
          !feedback.back().high_frequency() && feedback.size() == 3);
    callbacks[0](1, 2);
    attach();
    callbacks[0](3, 4);
    check(wakes == 3 && poll(now + 1s) == arc::Clock::time_point::max() && feedback.size() == 3);
    pads.remove(3);
    callbacks[1](5, 6);
    check(wakes == 3 && !pads.apply(state));
    attach();
    pads.clear();
    callbacks[2](7, 8);
    check(wakes == 3 && !pads.apply(state));
}
void failed_attachment() {
    arc::test::Temp logs;
    HostGamepads pads;
    pb::GamepadStatus status;
    {
        arc::log::Writer writer(logs.root, "arc-host.log");
        status = pads.attach(
            3,
            [](Motors) -> std::unique_ptr<VirtualGamepad> {
                throw std::system_error(std::make_error_code(std::errc::no_such_device));
            },
            [] {});
    }
    std::string text;
    for (auto &file : std::filesystem::directory_iterator(logs.root))
        text += arc::test::read(file.path());
    check(text.find("WARN could not attach controller slot 3: " + status.message()) != std::string::npos);
    check(!status.attached() && !status.message().empty() && status.index() == 3);
}
} // namespace
int main() {
    mapping();
    lifecycle();
    failed_attachment();
}
