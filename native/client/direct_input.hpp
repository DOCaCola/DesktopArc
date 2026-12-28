// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "channels.hpp"
#include "input.hpp"
#include "keymap.hpp"
#include "session_wake.hpp"
#include "session_status.hpp"
#include <bitset>
#include <mutex>

namespace arc::client {
// Encode each UI operation under one lock so a remap, shortcut or touch frame
// is accepted as a unit. The worker drains it in channel order.
class DirectInput {
    std::mutex mutex;
    std::shared_ptr<SessionWake> wake;
    bool observing = false;
    bool shared = false, watching = false, logs = false, remove_pending = false;
    desktoparc::v1::Role access_role = desktoparc::v1::ROLE_UNSPECIFIED;
    Presence presence;
    bool point_at(Point point, bool visible);
    // A quick view-only / control toggle must still release held keys on the host.
    bool release_pending = false, acquire_pending = false;
    bool typing = false, owns = false, pen_enabled = false, touch_enabled = false;
    keys::Platform client;
    keys::Keyboard keyboard;
    std::optional<keys::Profile> chosen;
    InputEncoder encoder;
    Gamepads gamepads;
    bool gamepad_enabled = false, console_enabled = false;
    Clock::time_point next_repeat = Clock::time_point::max();
    std::bitset<max_gamepads> stop_motors, removed;
    struct Record {
        Message message;
        Clock::time_point created;
    };
    // Leave room for key releases behind a large text operation.
    static constexpr size_t text_limit = ChannelWriter::capacity / Input::wire_size;
    std::deque<Record> reliable;
    std::optional<Record> pointer_record;
    std::array<std::optional<Record>, max_gamepads> states;
    void pad_changes(Gamepads::Changes changes);
    void pad_state(Message);
    std::bitset<max_displays> keyframes, paused, reported_pauses;
    std::vector<uint8_t> host_displays;
    // Displays that show a picture of the current stream. Positions on the
    // others may belong to another monitor.
    std::bitset<max_displays> current;
    // A pen or finger that touched without a current picture has to leave the
    // glass first.
    bool pen_stale = false;
    std::bitset<Input::max_contacts> fingers_stale;
    void append(Message);
    void actions(const keys::Actions &);
    void attention();
    void revoke();

    template <class F> bool submit(F encode, std::optional<uint32_t> display) {
        std::lock_guard lock(mutex);
        bool enabled = display ? owns && *display < host_displays.size() : typing;
        if (!enabled || reliable.size() >= text_limit + 1024 || !encode())
            return false;
        wake->notify();
        return true;
    }

  public:
    explicit DirectInput(keys::Platform platform) : client(platform), keyboard(platform, platform) {}
    void attach(std::shared_ptr<SessionWake> next);
    std::bitset<max_gamepads> detach();
    bool connect(desktoparc::v1::GamepadArrived pad);
    bool disconnect(uint32_t index);
    bool update(desktoparc::v1::GamepadState state);
    bool status(const desktoparc::v1::GamepadStatus &status);
    std::optional<desktoparc::v1::GamepadFeedback> feedback(std::string_view packet);
    void welcome(const desktoparc::v1::Hello &);
    void displays(const std::vector<uint8_t> &ids);
    void pictures(std::bitset<max_displays> shown);
    void agent_stopped();
    void access(desktoparc::v1::Role role);
    void participants(bool multiple);
    bool request_logs();
    bool remove_access();
    bool pointer_left(uint32_t display);
    void observe(bool value);
    enum class Mode { Waiting, Keyboard, Display };
    bool ownership(bool value, Mode mode);
    void configure(keys::Profile);
    bool key(uint16_t code, bool down);
    bool combination(std::span<const uint16_t>);
    bool secure_attention();
    bool console_sign_in(const char *user, const char *password);
    bool focus_caps_lock(bool enabled);
    bool text(std::span<const uint32_t> scalars);
    bool pointer(Point point);
    bool move(uint8_t display, int32_t dx, int32_t dy);
    bool button(Point point, uint16_t number, bool down);
    bool wheel(uint8_t display, uint16_t axis, int32_t delta);
    bool pen(Pen state);
    bool pen_leave(uint8_t display);
    bool touch(std::span<const Contact>);
    bool release();
    bool pause(uint32_t display, bool value);
    void request_keyframe(uint32_t display);
    struct Pending {
        std::bitset<max_displays> keyframes, paused, changed_pauses;
        uint32_t display_count;
        bool release, acquire, request_logs, remove_access;
        Clock::time_point deadline;
        std::bitset<max_gamepads> stopped;
    };
    Pending drain(ChannelWriter &writer);
};
} // namespace arc::client
