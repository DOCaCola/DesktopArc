// SPDX-License-Identifier: MPL-2.0
#include "injector.hpp"
#include <thread>
#include <utility>

namespace arc::console {
using namespace std::chrono_literals;
namespace {
using keys::WindowsKey;
constexpr WindowsKey caps_lock_key{WindowsKey::Kind::Scan, 0x3a}, left_shift{WindowsKey::Kind::Virtual, 0xa0};
constexpr uint16_t left_shift_scan = 0x2a;
// Apps such as the Notepad of Windows 11 take a key from the queue at once, but
// read the modifiers and the character of a Unicode key later. Keys that
// follow too closely lose Shift or become the character of a later key. That
// needs 5 ms between keys and 10 ms between Unicode keys.
constexpr auto key_spacing = 8ms, unicode_spacing = 16ms;
constexpr auto touch_repeat = 100ms;
constexpr uint16_t tip = 1, barrel = 2, inverted = 4, eraser = 8;
} // namespace

// Positions go from 0 to 65535 across a display.
std::optional<Position> Injector::locate(const Input &record) const {
    auto display = displays.find(record.display);
    if (display == displays.end())
        return {};
    const auto &area = display->second;
    auto pixel = [](int32_t from, int32_t to, uint16_t part) {
        return int32_t(from + int64_t(part) * std::max(to - from - 1, 0) / 65535);
    };
    return Position{pixel(area.left, area.right, record.x), pixel(area.top, area.bottom, record.y)};
}
void Injector::apply(const Input &record) {
    switch (record.kind) {
    case Input::KeyDown:
    case Input::KeyUp:
        return key(record.code, record.kind == Input::KeyDown);
    case Input::PointerMove:
    case Input::RelativeMove:
        // A newer record can overtake this one.
        if (!pointer_sequence || int32_t(record.sequence - *pointer_sequence) > 0)
            move(record);
        return;
    case Input::ButtonDown:
    case Input::ButtonUp:
        return button(record);
    case Input::Wheel:
        if (record.code <= 1)
            send(WheelEvent{record.code == 1, record.value});
        return;
    case Input::Text:
        return text(char32_t(record.value));
    case Input::ReleaseAll:
        return release_all();
    case Input::PenMove:
        return pen(record);
    case Input::PenLeave:
        return lift_pen();
    case Input::Touch:
        if (auto position = locate(record))
            arriving.push_back({record.code, *position});
        return;
    case Input::TouchFrame:
        return touch(std::exchange(arriving, {}));
    }
}
void Injector::move(const Input &record) {
    captured = record.kind == Input::RelativeMove;
    if (captured) {
        // The totals of an epoch start at zero. They include the motion of lost
        // records.
        auto last = totals && totals->epoch == record.code ? *totals : Totals{record.code, 0, 0};
        MotionEvent motion{int16_t(record.x - last.x), int16_t(record.y - last.y)};
        if (motion.x || motion.y)
            send(motion);
        totals = {record.code, record.x, record.y};
    } else if (auto position = locate(record)) {
        send(*position);
    }
    pointer_sequence = record.sequence;
}
void Injector::key(uint16_t usage, bool down) {
    auto key = keys::windows_key(usage);
    if (!key)
        return;
    if (down && !std::ranges::count(held_keys, *key))
        held_keys.push_back(*key);
    type(KeyEvent{*key, down}, key_spacing);
    if (!down)
        std::erase(held_keys, *key);
}
void Injector::button(const Input &record) {
    if (record.code < 1 || record.code > 5)
        return;
    const bool down = record.kind == Input::ButtonDown;
    std::vector<InputEvent> events;
    // The pointer record before the click can be lost.
    if (!captured)
        if (auto position = locate(record))
            events.push_back(*position);
    events.push_back(ButtonEvent{record.code, down});
    if (down && !std::ranges::count(held_buttons, record.code))
        held_buttons.push_back(record.code);
    desktop->send(events);
    if (!down)
        std::erase(held_buttons, record.code);
}
void Injector::type(const InputEvent &event, Clock::duration spacing) {
    std::this_thread::sleep_until(keyboard_ready);
    send(event);
    keyboard_ready = Clock::now() + spacing;
}
// Some apps ignore Unicode keys, so a character goes in as a key of the layout
// if there is one. A key that the client holds could turn it into a shortcut.
void Injector::text(char32_t character) {
    if (character > 0x10ffff || (character >= 0xd800 && character < 0xe000))
        return;
    std::u16string units;
    if (character < 0x10000)
        units = char16_t(character);
    else
        units = {char16_t(0xd7c0 + (character >> 10)), char16_t(0xdc00 + (character & 0x3ff))};
    if (held_keys.empty() && units.size() == 1) {
        if (auto key = desktop->key_for(character == '\n' ? u'\r' : units[0])) {
            const WindowsKey stroke{WindowsKey::Kind::Virtual, key->virtual_key};
            if (key->shift)
                type(KeyEvent{left_shift, true, left_shift_scan}, key_spacing);
            for (bool down : {true, false})
                type(KeyEvent{stroke, down, key->scan}, key_spacing);
            if (key->shift)
                type(KeyEvent{left_shift, false, left_shift_scan}, key_spacing);
            return;
        }
    }
    for (auto unit : units)
        for (bool down : {true, false})
            type(UnicodeEvent{unit, down}, unicode_spacing);
}
void Injector::sync_caps_lock(bool on) {
    if (desktop->caps_lock() == on)
        return;
    const InputEvent stroke[]{KeyEvent{caps_lock_key, true}, KeyEvent{caps_lock_key, false}};
    desktop->send(stroke);
}
void Injector::pen(const Input &record) {
    auto position = locate(record);
    if (!position)
        return;
    using enum PenSample::Contact;
    const bool touching = record.buttons & (tip | eraser);
    auto value = uint32_t(record.value);
    auto tilt = [](uint32_t degrees) { return std::clamp<int16_t>(int8_t(degrees), -90, 90); };
    pen_position = *position;
    desktop->move_pen({touching ? pen_touching ? Move : Down : pen_touching ? Up : Hover,
                       *position,
                       PenSample::Tool{bool(record.buttons & barrel), bool(record.buttons & inverted),
                                       bool(record.buttons & eraser), std::min<uint16_t>(record.code, 1024),
                                       uint16_t(uint16_t(value) % 360), tilt(value >> 24), tilt(value >> 16)}});
    pen_in_range = true;
    pen_touching = touching;
}
void Injector::lift_pen() {
    if (!pen_in_range)
        return;
    if (pen_touching)
        desktop->move_pen({PenSample::Contact::Up, pen_position, {}});
    pen_touching = false;
    desktop->move_pen({PenSample::Contact::Leave, pen_position, {}});
    pen_in_range = false;
}
// A frame lists every finger on the screen. The others lift where they were.
void Injector::touch(std::vector<Finger> frame) {
    using enum TouchPoint::Contact;
    auto contains = [](const std::vector<Finger> &list, uint16_t id) {
        return std::ranges::find(list, id, &Finger::id) != list.end();
    };
    std::vector<TouchPoint> points;
    for (auto &[id, position] : frame)
        points.push_back({id, position, contains(fingers, id) ? Move : Down});
    for (auto &[id, position] : fingers)
        if (!contains(frame, id))
            points.push_back({id, position, Up});
    if (points.empty())
        return;
    std::ranges::min_element(points, {}, &TouchPoint::id)->primary = true;
    // After a refusal the next attempt has to wait too.
    touched = Clock::now();
    desktop->touch(points);
    fingers = std::move(frame);
}
Clock::time_point Injector::touch_due() const {
    return fingers.empty() ? Clock::time_point::max() : touched + touch_repeat;
}
void Injector::release_all() {
    lift_pen();
    arriving.clear();
    touch({});
    std::vector<InputEvent> events;
    for (auto key = held_keys.rbegin(); key != held_keys.rend(); ++key)
        events.push_back(KeyEvent{*key, false});
    for (auto button : held_buttons)
        events.push_back(ButtonEvent{button, false});
    if (!events.empty())
        desktop->send(events);
    held_keys.clear();
    held_buttons.clear();
}
void Injector::reset() {
    pointer_sequence.reset();
    totals.reset();
    captured = false;
    release_all();
    desktop->remove_devices();
}
} // namespace arc::console
