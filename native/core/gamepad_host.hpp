// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include <functional>
#include <memory>

namespace arc::host {
struct XboxReport {
    uint16_t buttons = 0;
    uint8_t left_trigger = 0, right_trigger = 0;
    int16_t left_x = 0, left_y = 0, right_x = 0, right_y = 0;
    bool operator==(const XboxReport &) const = default;
};
XboxReport xbox_report(const desktoparc::v1::GamepadState &);

using Motors = std::function<void(uint8_t large, uint8_t small)>;
struct VirtualGamepad {
    virtual ~VirtualGamepad() = default;
    virtual void submit(const XboxReport &) = 0;
};
// The service owns the factory and all device handles. A driver callback
// only writes a motor sample and wakes the service loop.
using GamepadFactory = std::function<std::unique_ptr<VirtualGamepad>(Motors)>;
#ifdef _WIN32
// Empty when no compatible installed bus is available.
GamepadFactory windows_gamepads();
#endif

class HostGamepads {
    struct Inbox;
    struct Pad {
        std::shared_ptr<Inbox> inbox;
        std::unique_ptr<VirtualGamepad> device;
        std::optional<uint32_t> newest;
        XboxReport current;
        uint8_t large = 0, small = 0;
        Clock::time_point repeat = Clock::time_point::max();
    };
    std::array<Pad, max_gamepads> pads;
    uint32_t sequence = 0;

  public:
    desktoparc::v1::GamepadStatus attach(uint32_t index, const GamepadFactory &, std::function<void()> wake);
    void remove(uint32_t index);
    void clear();
    // Only changed reports count as user activity.
    bool apply(const desktoparc::v1::GamepadState &);
    Clock::time_point poll(Clock::time_point now,
                           const std::function<void(const desktoparc::v1::GamepadMessage &)> &send);
};
} // namespace arc::host
