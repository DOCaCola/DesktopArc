// SPDX-License-Identifier: MPL-2.0
#include "input.hpp"
#include "keymap.hpp"
#include <utility>
namespace arc::client {
using namespace desktoparc::v1;
using namespace std::chrono_literals;
namespace {
using enum Input::Kind;
void toggle(uint16_t &bits, unsigned shift, bool enabled) {
    uint16_t mask = 1u << shift;
    bits = enabled ? bits | mask : bits & ~mask;
}
Message arrival(const GamepadArrived &info) {
    ControlMessage message;
    *message.mutable_gamepad_arrived() = info;
    return {channels[0], message.SerializeAsString()};
}
} // namespace
Message InputEncoder::encode(Input record) {
    bool stylus = record.kind >= PenMove;
    bool motion = record.kind == PointerMove || record.kind == RelativeMove;
    record.modifiers = modifiers;
    if (!stylus)
        record.buttons = buttons;
    record.sequence = ++(stylus ? pen_sequence : motion ? pointer_sequence : input_sequence);
    auto bytes = record.encode();
    return {channels[stylus ? 8 : motion ? 2 : 1], std::string(bytes.begin(), bytes.end())};
}
Message InputEncoder::key(uint16_t usage, bool down) {
    if (keys::modifier(usage))
        toggle(modifiers, usage - 0xe0, down);
    return encode({down ? KeyDown : KeyUp, 0, usage});
}
Message InputEncoder::pointer(Point p) {
    relative = false;
    return encode({PointerMove, p.display, 0, 0, p.x, p.y});
}
Message InputEncoder::move(uint8_t display, int32_t dx, int32_t dy) {
    if (!relative) {
        ++epoch;
        relative = true;
        total_x = total_y = 0;
    }
    total_x += uint16_t(dx);
    total_y += uint16_t(dy);
    return encode({RelativeMove, display, epoch, 0, total_x, total_y});
}
Message InputEncoder::button(Point p, uint16_t number, bool down) {
    if (number >= 1 && number <= 16)
        toggle(buttons, number - 1, down);
    return encode({down ? ButtonDown : ButtonUp, p.display, number, 0, p.x, p.y});
}
Message InputEncoder::wheel(uint8_t display, uint16_t axis, int32_t delta) {
    return encode({Wheel, display, axis, delta});
}
Message InputEncoder::text(char32_t scalar) {
    if (scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff))
        throw std::invalid_argument("Unicode scalar");
    return encode({Text, 0, 0, int32_t(scalar)});
}
Message InputEncoder::pen(Pen pen) {
    auto p = pen.point;
    uint16_t bits = pen.touching | pen.barrel << 1 | pen.inverted << 2 | (pen.inverted && pen.touching) << 3;
    uint32_t value = uint32_t(uint8_t(pen.tilt_x)) << 24 | uint32_t(uint8_t(pen.tilt_y)) << 16 | pen.rotation;
    return encode(
        {PenMove, p.display, std::min<uint16_t>(1024, pen.pressure), int32_t(value), p.x, p.y, bits});
}
Message InputEncoder::pen_leave(uint8_t display) {
    return encode({PenLeave, display});
}
Message InputEncoder::touch(std::span<const Contact> fingers) {
    if (fingers.size() > Input::max_contacts)
        throw std::length_error("touch frame");
    Message message{channels[8], {}};
    message.data.reserve((fingers.size() + 1) * Input::wire_size);
    for (auto &[id, p] : fingers)
        message.data += encode({Touch, p.display, id, 0, p.x, p.y}).data;
    message.data += encode({TouchFrame}).data;
    return message;
}
void InputEncoder::reset_held() {
    modifiers = buttons = 0;
    relative = false;
}
Message InputEncoder::release_all() {
    modifiers = buttons = 0;
    return encode({ReleaseAll});
}
Message Gamepads::encode(const GamepadState &state) {
    GamepadMessage message;
    *message.mutable_state() = state;
    message.mutable_state()->set_sequence(++sequence);
    return {channels[3], message.SerializeAsString(), state.index()};
}
Gamepads::Changes Gamepads::set_active(bool enabled) {
    Changes changes;
    if (std::exchange(active, enabled) == enabled)
        return changes;
    for (auto &[index, pad] : pads) {
        if (active)
            changes.messages.push_back(arrival(pad.info));
        else {
            pad.last_feedback.reset();
            if (std::exchange(pad.motor_started, std::nullopt))
                changes.stop_motors.push_back(index);
        }
    }
    if (active)
        for (auto &[index, pad] : pads)
            if (pad.state)
                changes.messages.push_back(encode(*pad.state));
    return changes;
}
Gamepads::Changes Gamepads::connect(GamepadArrived info) {
    Changes changes;
    auto index = info.index();
    auto &pad = pads[index];
    if (pad.motor_started)
        changes.stop_motors.push_back(index);
    if (active)
        changes.messages.push_back(arrival(info));
    pad = Pad{std::move(info), {}, {}, {}, {}};
    return changes;
}
Gamepads::Changes Gamepads::disconnect(uint32_t index) {
    Changes changes;
    if (auto removed = pads.extract(index); removed && removed.mapped().motor_started)
        changes.stop_motors.push_back(index);
    if (active) {
        ControlMessage message;
        message.mutable_gamepad_removed()->set_index(index);
        changes.messages.push_back({channels[0], message.SerializeAsString()});
    }
    return changes;
}
std::optional<Message> Gamepads::update(GamepadState state) {
    auto found = pads.find(state.index());
    if (found == pads.end())
        return {};
    while (state.touches_size() > 2)
        state.mutable_touches()->RemoveLast();
    auto &current = found->second.state.emplace(std::move(state));
    if (active)
        return encode(current);
    return {};
}
bool Gamepads::changed(const GamepadStatus &status) {
    auto it = pads.find(status.index());
    if (it == pads.end())
        return false;
    auto &last = it->second.status;
    if (last && last->attached() == status.attached() && last->emulated() == status.emulated() &&
        last->message() == status.message())
        return false;
    last = status;
    return true;
}
bool Gamepads::ticking() const {
    return active && std::ranges::any_of(pads, [](const auto &pair) {
               return pair.second.state || pair.second.motor_started;
           });
}
Gamepads::Changes Gamepads::poll(Clock::time_point now, bool repeat) {
    Changes changes;
    for (auto &[index, pad] : pads) {
        if (pad.motor_started && now - *pad.motor_started >= 250ms) {
            pad.motor_started.reset();
            changes.stop_motors.push_back(index);
        }
        if (pad.motor_started)
            changes.motor_deadline = std::min(changes.motor_deadline, *pad.motor_started + 250ms);
        if (repeat && active && pad.state)
            changes.messages.push_back(encode(*pad.state));
    }
    return changes;
}
std::optional<GamepadFeedback> Gamepads::feedback(std::string_view packet, Clock::time_point now) {
    GamepadMessage message;
    if (packet.size() > max_frame || !message.ParseFromArray(packet.data(), int(packet.size())))
        throw std::invalid_argument("gamepad feedback");
    if (!message.has_feedback() || !active)
        return {};
    auto f = message.feedback();
    auto it = pads.find(f.index());
    if (it == pads.end())
        return {};
    auto &pad = it->second;
    if (pad.last_feedback && int32_t(f.sequence() - *pad.last_feedback) <= 0)
        return {};
    pad.last_feedback = f.sequence();
    auto clamp = [](uint32_t n) { return std::min(n, 65535u); };
    f.set_low_frequency(clamp(f.low_frequency()));
    f.set_high_frequency(clamp(f.high_frequency()));
    f.set_left_trigger(clamp(f.left_trigger()));
    f.set_right_trigger(clamp(f.right_trigger()));
    if (f.low_frequency() || f.high_frequency() || f.left_trigger() || f.right_trigger())
        pad.motor_started = now;
    else
        pad.motor_started.reset();
    return f;
}
} // namespace arc::client
