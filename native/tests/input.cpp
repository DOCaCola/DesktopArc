// SPDX-License-Identifier: MPL-2.0
#include "input.hpp"
#include "arc_keyboard.h"
#include <iostream>

namespace {
using namespace arc::client;
using namespace desktoparc::v1;
using namespace std::chrono_literals;
void require(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}
arc::Input read(const Message &m, size_t index = 0) {
    return arc::Input::decode({reinterpret_cast<const uint8_t *>(m.data.data()) + index * 20, 20});
}
void input() {
    InputEncoder e;
    require(read(e.key(0xe1, true)).modifiers == 2, "shift");
    auto click = e.button({2, 3, 4}, 2, true);
    require(click.channel.label == "input" && !click.channel.unreliable &&
                read(click) == arc::Input{4, 2, 2, 0, 3, 4, 2, 2, 2},
            "button");
    auto point = e.pointer({4, 55, 66});
    require(point.channel.label == "pointer" && point.channel.unreliable &&
                read(point) == arc::Input{3, 4, 0, 0, 55, 66, 2, 2, 1},
            "position");
    auto first = read(e.move(4, -4, 65535));
    auto next = read(e.move(4, 8, 2));
    require(first.code == 1 && first.x == 65532 && next.x == 4 && next.y == 1 && next.sequence == 3,
            "relative totals");
    e.pointer({1, 1, 1});
    auto restarted = read(e.move(1, 10, 10));
    require(restarted.code == 2 && restarted.x == 10 && restarted.y == 10, "epoch");
    auto pen = e.pen({{5, 120, 255}, 2048, 270, -3, 9, true, false, true});
    require(pen.channel.label == "pen" && !pen.channel.unreliable &&
                read(pen) == arc::Input{10, 5, 1024, int32_t(0xfd09010e), 120, 255, 13, 2, 1},
            "pen state");
    require(read(e.pen_leave(5)).buttons == 0, "pen leave");
    auto touch = e.touch(std::array{Contact{2, {0, 20, 30}}, Contact{3, {1, 22, 32}}});
    require(touch.data.size() == 60 && read(touch).kind == 12 && read(touch, 1).code == 3 &&
                read(touch, 2) == arc::Input{13, 0, 0, 0, 0, 0, 0, 2, 5},
            "frame terminator");
    require(read(e.touch({})).kind == 13, "lift last finger");
    require(read(e.wheel(4, 1, -120)).value == -120 && read(e.text(U'界')).value == 0x754c, "text and wheel");
    e.button({2, 3, 4}, 2, false);
    require(read(e.release_all()) == arc::Input{7, 0, 0, 0, 0, 0, 0, 0, 6}, "release all");
}
void batched_input() {
    InputEncoder encoder;
    auto decode = [](const Message &m) {
        return arc::InputBatch::decode({reinterpret_cast<const uint8_t *>(m.data.data()), m.data.size()});
    };
    auto reject = [&](Message m) {
        try {
            decode(m);
        } catch (const std::invalid_argument &) {
            return;
        }
        throw std::runtime_error("invalid input message accepted");
    };
    auto contacts = std::array{Contact{1, {1, 100, 200}}, Contact{9, {1, 300, 400}}};
    auto frame = encoder.touch(contacts);
    auto batch = decode(frame);
    require(batch.records().size() == 3 && batch.records()[2].kind == arc::Input::TouchFrame, "full frame");
    auto lifted = decode(encoder.touch({}));
    require(lifted.records().size() == 1 && lifted.records().front().kind == arc::Input::TouchFrame, "lift");
    contacts[1].id = 1;
    reject(encoder.touch(contacts));
    contacts[1].id = 10;
    reject(encoder.touch(contacts));
    frame.data.pop_back();
    reject(frame);
    frame.data.resize(2 * arc::Input::wire_size);
    reject(frame);
    frame.data += encoder.key(4, true).data;
    reject(frame);
    auto keys = encoder.key(4, true);
    keys.data += encoder.key(4, false).data;
    auto pair = decode(keys);
    require(pair.records().size() == 2 && pair.records()[0].kind == arc::Input::KeyDown &&
                pair.records()[1].kind == arc::Input::KeyUp,
            "coalesced keys");
}
void keyboard_api() {
    require(arc_mac_key_usage(0x0a, false) == 0x64 && arc_mac_key_usage(0x0a, true) == 0x35, "ISO");
    auto defaults = arc_keyboard_defaults(ARC_KEY_MAC, ARC_KEY_WINDOWS);
    require(defaults.layout == ARC_KEY_MAC && defaults.convert_shortcuts && defaults.delay_modifiers,
            "Mac defaults");
    auto targets = arc_remap_targets();
    require(targets.count > 0 && !arc_key_name(0xffff, ARC_KEY_WINDOWS), "HID names");
    for (auto key : std::span(targets.keys, targets.count))
        require(arc_key_name(key, ARC_KEY_WINDOWS), "named remap target");
    auto entry = arc_key_entry(ARC_KEY_WINDOWS, 0, 0);
    require(entry.secure_attention && !entry.usages.count, "secure attention menu");
    for (auto platform : {ARC_KEY_MAC, ARC_KEY_WINDOWS}) {
        for (size_t group = 0; group < arc_key_group_count(platform); ++group) {
            auto section = arc_key_group(platform, group);
            require(*section.title && section.count, "menu group");
            for (size_t i = 0; i < section.count; ++i) {
                auto item = arc_key_entry(platform, group, i);
                require(*item.title && item.secure_attention == !item.usages.count, "menu entry");
            }
        }
    }
}
void pads() {
    auto now = arc::Clock::now();
    Gamepads pads;
    GamepadArrived info;
    info.set_index(3);
    info.set_rumble(true);
    require(pads.connect(info).messages.empty(), "inactive arrival");
    GamepadState state;
    state.set_index(3);
    state.set_buttons(129);
    for (int i = 1; i <= 3; i++)
        state.add_touches()->set_finger(i);
    require(!pads.update(state) && !pads.ticking(), "no input ownership");
    auto activation = pads.set_active(true);
    require(activation.messages.size() == 2 && pads.ticking(), "replay input");
    ControlMessage control;
    GamepadMessage msg;
    require(activation.messages[0].channel.label == "control" &&
                control.ParseFromString(activation.messages[0].data) && control.gamepad_arrived().rumble(),
            "arrival");
    auto &update = activation.messages[1];
    require(update.channel.label == "gamepad" && update.channel.unreliable &&
                msg.ParseFromString(update.data) && msg.state().buttons() == 129 &&
                msg.state().touches_size() == 2 && msg.state().sequence() == 1,
            "state");
    auto rumble = [&](uint32_t seq) {
        GamepadMessage m;
        auto &f = *m.mutable_feedback();
        f.set_index(3);
        f.set_sequence(seq);
        f.set_left_trigger(70000);
        return pads.feedback(m.SerializeAsString(), now);
    };
    require(rumble(UINT32_MAX)->left_trigger() == 65535 && rumble(0) && !rumble(UINT32_MAX) && !rumble(0),
            "feedback sequence");
    auto repeat = pads.poll(now + 249ms, true);
    require(repeat.stop_motors.empty() && msg.ParseFromString(repeat.messages.at(0).data) &&
                msg.state().sequence() == 2,
            "repeat");
    require(repeat.motor_deadline == now + 250ms, "motor deadline independent of state repeat");
    auto expired = pads.poll(now + 250ms, false);
    require(expired.messages.empty() && expired.motor_deadline == arc::Clock::time_point::max() &&
                expired.stop_motors == std::vector<uint32_t>{3},
            "motor timeout");
    GamepadStatus status;
    status.set_index(3);
    require(pads.changed(status) && !pads.changed(status), "status change");
    require(rumble(1) && pads.set_active(false).stop_motors == std::vector<uint32_t>{3} && !rumble(2),
            "ownership loss");
    pads.set_active(true);
    require(!pads.changed(status) && rumble(0), "regain");
    auto removed = pads.disconnect(3);
    require(removed.stop_motors.size() == 1 && control.ParseFromString(removed.messages.at(0).data) &&
                control.gamepad_removed().index() == 3 && !pads.ticking(),
            "remove");
}
} // namespace
int main() try {
    input();
    batched_input();
    keyboard_api();
    pads();
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
