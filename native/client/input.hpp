// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include <map>
#include <vector>

namespace arc::client {
struct Message {
    Channel channel;
    std::string data;
    uint32_t slot = 0;
};
struct Point {
    uint8_t display;
    uint16_t x, y;
};
struct Pen {
    Point point;
    uint16_t pressure, rotation;
    int8_t tilt_x, tilt_y;
    bool touching, barrel, inverted;
};
struct Contact {
    uint8_t id;
    Point point;
};
class InputEncoder {
    uint16_t modifiers = 0, buttons = 0, epoch = 0, total_x = 0, total_y = 0;
    bool relative = false;
    uint32_t input_sequence = 0, pointer_sequence = 0, pen_sequence = 0;
    Message encode(Input record);

  public:
    Message key(uint16_t usage, bool down);
    Message pointer(Point point);
    Message move(uint8_t display, int32_t dx, int32_t dy);
    Message button(Point point, uint16_t number, bool down);
    Message wheel(uint8_t display, uint16_t axis, int32_t delta);
    Message text(char32_t scalar);
    Message pen(Pen state);
    Message pen_leave(uint8_t display);
    Message touch(std::span<const Contact> fingers);
    void reset_held();
    Message release_all();
};

class Gamepads {
    struct Pad {
        desktoparc::v1::GamepadArrived info;
        std::optional<desktoparc::v1::GamepadState> state;
        std::optional<desktoparc::v1::GamepadStatus> status;
        std::optional<uint32_t> last_feedback;
        std::optional<Clock::time_point> motor_started;
    };
    bool active = false;
    uint32_t sequence = 0;
    std::map<uint32_t, Pad> pads;
    Message encode(const desktoparc::v1::GamepadState &);

  public:
    static constexpr std::chrono::milliseconds period{100};
    struct Changes {
        std::vector<Message> messages;
        std::vector<uint32_t> stop_motors;
        Clock::time_point motor_deadline = Clock::time_point::max();
    };
    Changes set_active(bool enabled);
    Changes connect(desktoparc::v1::GamepadArrived info);
    Changes disconnect(uint32_t index);
    std::optional<Message> update(desktoparc::v1::GamepadState state);
    bool changed(const desktoparc::v1::GamepadStatus &status);
    bool ticking() const;
    bool connected(uint32_t index) const { return pads.contains(index); }
    Changes poll(Clock::time_point now, bool repeat);
    std::optional<desktoparc::v1::GamepadFeedback> feedback(std::string_view packet, Clock::time_point now);
};
} // namespace arc::client
