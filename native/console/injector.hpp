// SPDX-License-Identifier: MPL-2.0
// Puts the input records of one session into the desktop. The injector
// remembers held keys and buttons, the pen and the fingers, so a session can
// release them when the client gives up control or disconnects.
#pragma once
#include "keymap.hpp"
#include "session.hpp"
#include <map>
#include <memory>
#include <variant>

namespace arc::console {
// In pixels on the virtual desktop
struct Position {
    int32_t x, y;
    bool operator==(const Position &) const = default;
};
struct Area {
    int32_t left, top, right, bottom;
};

struct KeyEvent {
    keys::WindowsKey key;
    bool down;
    // Apps can read the scan code of a virtual key.
    uint16_t scan = 0;
    bool operator==(const KeyEvent &) const = default;
};
// A UTF-16 unit without a key
struct UnicodeEvent {
    char16_t unit;
    bool down;
    bool operator==(const UnicodeEvent &) const = default;
};
struct MotionEvent {
    int32_t x, y;
    bool operator==(const MotionEvent &) const = default;
};
// Buttons 1 to 5 are left, right, middle, back and forward.
struct ButtonEvent {
    uint16_t button;
    bool down;
    bool operator==(const ButtonEvent &) const = default;
};
struct WheelEvent {
    bool horizontal;
    int32_t delta;
    bool operator==(const WheelEvent &) const = default;
};
using InputEvent = std::variant<KeyEvent, UnicodeEvent, Position, MotionEvent, ButtonEvent, WheelEvent>;

struct PenSample {
    enum class Contact { Hover, Down, Move, Up, Leave };
    struct Tool {
        bool barrel, inverted, eraser;
        uint16_t pressure, rotation;
        int16_t tilt_x, tilt_y;
        bool operator==(const Tool &) const = default;
    };
    Contact contact;
    Position position;
    // Empty when the injector lifts the pen
    std::optional<Tool> tool;
    bool operator==(const PenSample &) const = default;
};
struct TouchPoint {
    enum class Contact { Down, Move, Up };
    uint16_t id;
    Position position;
    Contact contact;
    bool primary = false;
    bool operator==(const TouchPoint &) const = default;
};
struct LayoutKey {
    uint16_t virtual_key, scan;
    bool shift;
};

// The desktop that has the input. Its functions throw if Windows refuses.
struct InputDesktop {
    virtual ~InputDesktop() = default;
    virtual void send(std::span<const InputEvent>) = 0;
    // The first sample adds a pen to the computer, the first frame a touch
    // screen.
    virtual void move_pen(const PenSample &) = 0;
    virtual void touch(std::span<const TouchPoint>) = 0;
    virtual void remove_devices() = 0;
    virtual bool caps_lock() const = 0;
    // The key that types a UTF-16 unit in the foreground window, alone or with
    // Shift
    virtual std::optional<LayoutKey> key_for(char16_t unit) const = 0;
};

class Injector {
    struct Totals {
        uint16_t epoch, x, y;
    };
    struct Finger {
        uint16_t id;
        Position position;
    };
    std::unique_ptr<InputDesktop> desktop;
    std::map<uint8_t, Area> displays;
    std::vector<keys::WindowsKey> held_keys;
    std::vector<uint16_t> held_buttons;
    std::optional<uint32_t> pointer_sequence;
    std::optional<Totals> totals;
    // The client captures the mouse. A click leaves the pointer where it is.
    bool captured = false;
    Position pen_position{};
    bool pen_in_range = false, pen_touching = false;
    std::vector<Finger> arriving, fingers;
    Clock::time_point touched{}, keyboard_ready{};

    std::optional<Position> locate(const Input &) const;
    void send(const InputEvent &event) { desktop->send({&event, 1}); }
    void move(const Input &);
    void key(uint16_t usage, bool down);
    void button(const Input &);
    void type(const InputEvent &, Clock::duration spacing);
    void text(char32_t character);
    void pen(const Input &);
    void lift_pen();
    void touch(std::vector<Finger> frame);

  public:
    explicit Injector(std::unique_ptr<InputDesktop> desktop) : desktop(std::move(desktop)) {}
    // Where the streamed displays are on the virtual desktop
    void set_displays(std::map<uint8_t, Area> areas) { displays = std::move(areas); }
    // The last pointer record that went in
    uint32_t last_pointer_sequence() const { return pointer_sequence.value_or(0); }
    // Takes the records of an InputBatch in their order.
    void apply(const Input &record);
    void sync_caps_lock(bool on);
    void release_all();
    // The session ended.
    void reset();
    // Windows drops a finger that it hears nothing of for a while. Repeat the
    // last frame by this time.
    Clock::time_point touch_due() const;
    void repeat_touch() { touch(fingers); }
};
} // namespace arc::console
