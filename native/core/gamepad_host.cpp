// SPDX-License-Identifier: MPL-2.0
#include "log.hpp"
#include "gamepad_host.hpp"
#include <mutex>
#include <system_error>
#include <utility>

namespace arc::host {
using namespace std::chrono_literals;
namespace pb = desktoparc::v1;

XboxReport xbox_report(const pb::GamepadState &state) {
    // DesktopArc button order through D-pad Right. Additional buttons
    // have no representation on a wired Xbox 360 controller.
    constexpr uint16_t masks[]{0x1000, 0x2000, 0x4000, 0x8000, 0x0020, 0x0400, 0x0010, 0x0040,
                               0x0080, 0x0100, 0x0200, 0x0001, 0x0002, 0x0004, 0x0008};
    uint16_t buttons = 0;
    for (size_t i = 0; i < std::size(masks); ++i)
        if ((state.buttons() >> i) & 1)
            buttons |= masks[i];
    auto trigger = [](uint32_t value) { return uint8_t(std::min(value, 65535u) >> 8); };
    auto axis = [](int32_t value) { return int16_t(std::clamp(value, -32768, 32767)); };
    return {buttons,
            trigger(state.left_trigger()),
            trigger(state.right_trigger()),
            axis(state.left_x()),
            axis(state.left_y()),
            axis(state.right_x()),
            axis(state.right_y())};
}

struct HostGamepads::Inbox {
    std::mutex mutex;
    std::optional<std::pair<uint8_t, uint8_t>> sample;
    std::function<void()> wake;
    explicit Inbox(std::function<void()> notify) : wake(std::move(notify)) {}
    void store(uint8_t large, uint8_t small) {
        bool pending;
        {
            std::lock_guard lock(mutex);
            pending = sample.has_value();
            sample.emplace(large, small);
        }
        if (!pending)
            wake();
    }
    auto take() {
        std::lock_guard lock(mutex);
        return std::exchange(sample, std::nullopt);
    }
};

pb::GamepadStatus HostGamepads::attach(uint32_t index, const GamepadFactory &factory,
                                       std::function<void()> wake) {
    auto &pad = pads.at(index);
    remove(index);
    pb::GamepadStatus status;
    status.set_index(index);
    status.set_emulated(pb::GAMEPAD_KIND_XBOX);
    auto inbox = std::make_shared<Inbox>(std::move(wake));
    try {
        auto device = factory([target = std::weak_ptr(inbox)](uint8_t large, uint8_t small) {
            if (auto active = target.lock())
                active->store(large, small);
        });
        device->submit({});
        pad.inbox = std::move(inbox);
        pad.device = std::move(device);
        status.set_attached(true);
    } catch (const std::system_error &error) {
        status.set_message(arc::diagnostic(error));
        log::write(log::Level::Warning, "could not attach controller slot " + std::to_string(index) +
                                            ": " + status.message());
    }
    return status;
}
void HostGamepads::remove(uint32_t index) {
    pads.at(index) = {};
}
void HostGamepads::clear() {
    pads = {};
}
bool HostGamepads::apply(const pb::GamepadState &state) {
    if (state.index() >= pads.size())
        return false;
    auto &pad = pads[state.index()];
    if (!pad.device || (pad.newest && int32_t(state.sequence() - *pad.newest) <= 0))
        return false;
    pad.newest = state.sequence();
    auto report = xbox_report(state);
    if (pad.current == report)
        return false;
    pad.device->submit(report);
    pad.current = report;
    return true;
}
Clock::time_point HostGamepads::poll(Clock::time_point now,
                                     const std::function<void(const pb::GamepadMessage &)> &send) {
    auto next = Clock::time_point::max();
    for (uint32_t index = 0; index < pads.size(); ++index) {
        auto &pad = pads[index];
        if (!pad.device)
            continue;
        auto update = pad.inbox->take();
        if (update || now >= pad.repeat) {
            if (update) {
                pad.large = update->first;
                pad.small = update->second;
            }
            pb::GamepadMessage message;
            auto feedback = message.mutable_feedback();
            feedback->set_index(index);
            feedback->set_sequence(++sequence);
            feedback->set_low_frequency(pad.large * 257u);
            feedback->set_high_frequency(pad.small * 257u);
            send(message);
            pad.repeat = pad.large || pad.small ? now + 100ms : Clock::time_point::max();
        }
        next = std::min(next, pad.repeat);
    }
    return next;
}
} // namespace arc::host
