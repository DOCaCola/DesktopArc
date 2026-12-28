// SPDX-License-Identifier: MPL-2.0
#include "direct_input.hpp"
#include <utility>
namespace arc::client {
namespace pb = desktoparc::v1;

void DirectInput::attach(std::shared_ptr<SessionWake> next) {
    std::lock_guard lock(mutex);
    wake = std::move(next);
    release_pending = observing;
    acquire_pending = false;
    host_displays.clear();
    keyframes.reset();
    reported_pauses.reset();
    encoder = InputEncoder{};
}
std::bitset<max_gamepads> DirectInput::detach() {
    std::lock_guard lock(mutex);
    wake.reset();
    shared = watching = logs = remove_pending = false;
    access_role = pb::ROLE_UNSPECIFIED;
    presence = {};
    revoke();
    removed.reset();
    host_displays.clear();
    return std::exchange(stop_motors, {});
}
void DirectInput::welcome(const pb::Hello &hello) {
    std::lock_guard lock(mutex);
    auto host = hello.platform() == pb::PLATFORM_MACOS ? keys::Platform::Mac : keys::Platform::Windows;
    keyboard = keys::Keyboard(client, host);
    if (chosen)
        keyboard.configure(*chosen);
    pen_enabled = hello.pen_input();
    touch_enabled = hello.touch_input();
    gamepad_enabled = hello.gamepad_input();
    console_enabled = hello.console_sign_in();
}
void DirectInput::displays(const std::vector<uint8_t> &ids) {
    std::lock_guard lock(mutex);
    host_displays = ids;
    presence = {};
    for (auto i = host_displays.size(); i < max_displays; ++i) {
        keyframes.reset(i);
        paused.reset(i);
        reported_pauses.reset(i);
    }
    pointer_record.reset();
}
void DirectInput::pictures(std::bitset<max_displays> shown) {
    std::lock_guard lock(mutex);
    current = shown;
}
void DirectInput::revoke() {
    typing = owns = false;
    pad_changes(gamepads.set_active(false));
    states = {};
    next_repeat = Clock::time_point::max();
    reliable.clear();
    pointer_record.reset();
    keyboard.reset();
    encoder.reset_held();
}
void DirectInput::agent_stopped() {
    std::lock_guard lock(mutex);
    // Never replay keys or text into a different console. Keep the grant
    // in the session until the replacement agent responds.
    bool release = typing;
    revoke();
    if (release)
        append(encoder.release_all());
}
void DirectInput::observe(bool value) {
    std::lock_guard lock(mutex);
    observing = value;
    if (observing) {
        revoke();
        release_pending = true;
    }
    acquire_pending = !observing;
    if (wake)
        wake->notify();
}
bool DirectInput::ownership(bool value, Mode mode) {
    std::lock_guard lock(mutex);
    if (value && access_role != pb::ROLE_CONTROLLER && access_role != pb::ROLE_OWNER)
        throw std::invalid_argument("input granted to a viewer");
    bool granted = value && !observing && !release_pending;
    watching = mode == Mode::Display && !value;
    if (!watching)
        presence = {};
    if (!granted)
        revoke();
    else {
        typing = mode != Mode::Waiting;
        owns = mode == Mode::Display;
        pad_changes(gamepads.set_active(owns && gamepad_enabled));
    }
    return granted;
}
void DirectInput::pad_state(Message message) {
    auto slot = message.slot;
    states[slot] = Record{std::move(message), Clock::now()};
}
void DirectInput::pad_changes(Gamepads::Changes changes) {
    for (auto index : changes.stop_motors)
        stop_motors.set(index);
    for (auto &message : changes.messages) {
        if (message.channel.unreliable)
            pad_state(std::move(message));
        else
            append(std::move(message));
    }
}
bool DirectInput::connect(pb::GamepadArrived pad) {
    std::lock_guard lock(mutex);
    auto slot = pad.index();
    if (slot >= max_gamepads)
        return false;
    if (gamepads.connected(slot)) {
        removed.set(slot);
        states[slot].reset();
    }
    pad_changes(gamepads.connect(std::move(pad)));
    if (wake)
        wake->notify();
    return true;
}
bool DirectInput::disconnect(uint32_t index) {
    std::lock_guard lock(mutex);
    if (!gamepads.connected(index))
        return false;
    removed.set(index);
    states[index].reset();
    pad_changes(gamepads.disconnect(index));
    if (wake)
        wake->notify();
    return true;
}
bool DirectInput::update(pb::GamepadState state) {
    std::lock_guard lock(mutex);
    if (!gamepads.connected(state.index()))
        return false;
    if (auto message = gamepads.update(std::move(state))) {
        pad_state(std::move(*message));
        wake->notify();
    }
    return true;
}
bool DirectInput::status(const pb::GamepadStatus &status) {
    std::lock_guard lock(mutex);
    return owns && gamepad_enabled && gamepads.changed(status);
}
std::optional<pb::GamepadFeedback> DirectInput::feedback(std::string_view packet) {
    std::lock_guard lock(mutex);
    return gamepads.feedback(packet, Clock::now());
}
void DirectInput::configure(keys::Profile profile) {
    std::lock_guard lock(mutex);
    chosen = std::move(profile);
    keyboard.configure(*chosen);
}
void DirectInput::append(Message message) {
    reliable.push_back({std::move(message), Clock::now()});
}
void DirectInput::attention() {
    pb::ControlMessage message;
    message.mutable_secure_attention();
    append({channels[0], message.SerializeAsString()});
}
void DirectInput::actions(const keys::Actions &batch) {
    for (auto &step : batch) {
        if (step.kind == keys::Action::Kind::SecureAttention)
            attention();
        else
            append(encoder.key(step.key, step.kind == keys::Action::Kind::Down));
    }
}
bool DirectInput::key(uint16_t code, bool down) {
    return submit([&] {
        actions(keyboard.key(code, down));
        return true;
    }, std::nullopt);
}
bool DirectInput::combination(std::span<const uint16_t> chord) {
    return submit([&] {
        actions(keyboard.combination(chord));
        return true;
    }, std::nullopt);
}
bool DirectInput::console_sign_in(const char *user, const char *password) {
    return submit([&] {
        if (!console_enabled)
            return false;
        pb::ControlMessage message;
        auto credentials = message.mutable_console_sign_in();
        credentials->set_user_name(user);
        credentials->set_password(password);
        if (message.ByteSizeLong() > 64 * 1024)
            return false;
        // An ownership change discards this command along with held input.
        append({channels[0], message.SerializeAsString()});
        return true;
    }, 0);
}
bool DirectInput::secure_attention() {
    return submit([&] {
        attention();
        return true;
    }, 0);
}
bool DirectInput::focus_caps_lock(bool enabled) {
    return submit([&] {
        pb::ControlMessage message;
        message.mutable_focus_lock_keys()->set_caps_lock(enabled);
        append({channels[0], message.SerializeAsString()});
        return true;
    }, 0);
}
bool DirectInput::text(std::span<const uint32_t> scalars) {
    return submit([&] {
        if (reliable.size() > text_limit || scalars.size() > text_limit - reliable.size() ||
            std::ranges::any_of(scalars,
                                [](auto ch) { return ch > 0x10ffff || (ch >= 0xd800 && ch <= 0xdfff); }))
            return false;
        for (auto scalar : scalars)
            append(encoder.text(scalar));
        return true;
    }, std::nullopt);
}
void DirectInput::access(pb::Role role) {
    std::lock_guard lock(mutex);
    access_role = role;
}
bool DirectInput::remove_access() {
    std::lock_guard lock(mutex);
    if (access_role == pb::ROLE_UNSPECIFIED || remove_pending)
        return false;
    remove_pending = true;
    wake->notify();
    return true;
}
bool DirectInput::request_logs() {
    std::lock_guard lock(mutex);
    if (access_role != pb::ROLE_OWNER)
        return false;
    logs = true;
    wake->notify();
    return true;
}
void DirectInput::participants(bool multiple) {
    std::lock_guard lock(mutex);
    shared = multiple;
    if (!shared)
        presence = {};
}
bool DirectInput::point_at(Point point, bool visible) {
    std::lock_guard lock(mutex);
    if (point.display >= host_displays.size() || (visible && !current.test(point.display)))
        return false;
    point.display = host_displays[point.display];
    if (owns && visible)
        pointer_record = Record{encoder.pointer(point), Clock::now()};
    else if (shared && watching)
        presence.point(point.display, point.x, point.y, visible);
    else
        return false;
    wake->notify();
    return true;
}
bool DirectInput::pointer(Point point) {
    return point_at(point, true);
}
bool DirectInput::pointer_left(uint32_t display) {
    return display < max_displays && point_at({uint8_t(display), 0, 0}, false);
}
bool DirectInput::move(uint8_t display, int32_t dx, int32_t dy) {
    std::lock_guard lock(mutex);
    if (!owns || display >= host_displays.size())
        return false;
    pointer_record = Record{encoder.move(host_displays[display], dx, dy), Clock::now()};
    wake->notify();
    return true;
}
bool DirectInput::button(Point point, uint16_t number, bool down) {
    return submit(
        [&] {
            const bool usable = current.test(point.display);
            if (down && !usable)
                return false;
            if (down)
                actions(keyboard.button_down());
            // Without a display the host releases the button where the pointer is.
            point.display = usable ? host_displays[point.display] : uint8_t(max_displays);
            append(encoder.button(point, number, down));
            return true;
        },
        point.display);
}
bool DirectInput::wheel(uint8_t display, uint16_t axis, int32_t delta) {
    return submit(
        [&] {
            append(encoder.wheel(host_displays[display], axis, delta));
            return true;
        },
        display);
}
bool DirectInput::pen(Pen state) {
    return submit(
        [&] {
            if (!pen_enabled)
                return false;
            const bool usable = current.test(state.point.display);
            pen_stale = state.touching && (pen_stale || !usable);
            state.point.display = host_displays[state.point.display];
            append(usable && !pen_stale ? encoder.pen(state) : encoder.pen_leave(state.point.display));
            return true;
        },
        state.point.display);
}
bool DirectInput::pen_leave(uint8_t display) {
    return submit(
        [&] {
            if (!pen_enabled)
                return false;
            append(encoder.pen_leave(host_displays[display]));
            return true;
        },
        display);
}
bool DirectInput::touch(std::span<const Contact> fingers) {
    return submit([&] {
        if (!touch_enabled)
            return false;
        std::bitset<Input::max_contacts> ids;
        std::array<Contact, Input::max_contacts> mapped;
        size_t used = 0;
        auto stale = fingers_stale;
        for (auto finger : fingers) {
            if (finger.point.display >= host_displays.size() || finger.id >= ids.size() || ids.test(finger.id))
                return false;
            ids.set(finger.id);
            if (!current.test(finger.point.display))
                stale.set(finger.id);
            if (stale.test(finger.id))
                continue;
            finger.point.display = host_displays[finger.point.display];
            mapped[used++] = finger;
        }
        fingers_stale = stale & ids;
        append(encoder.touch({mapped.data(), used}));
        return true;
    }, 0);
}
bool DirectInput::release() {
    return submit([&] {
        keyboard.reset();
        append(encoder.release_all());
        return true;
    }, std::nullopt);
}
bool DirectInput::pause(uint32_t display, bool value) {
    std::lock_guard lock(mutex);
    if (display >= max_displays || (value && display >= host_displays.size()))
        return false;
    // The window can become visible while reconnecting. Allow it to
    // withdraw a remembered pause before a fresh display offer arrives.
    paused.set(display, value);
    if (wake)
        wake->notify();
    return true;
}
void DirectInput::request_keyframe(uint32_t display) {
    std::lock_guard lock(mutex);
    if (display < host_displays.size()) {
        keyframes.set(display);
        wake->notify();
    }
}
DirectInput::Pending DirectInput::drain(ChannelWriter &writer) {
    std::lock_guard lock(mutex);
    if (release_pending)
        writer.discard_input();
    for (uint32_t slot = 0; slot < max_gamepads; ++slot)
        if (removed.test(slot))
            writer.discard_gamepad(slot);
    removed.reset();
    auto now = Clock::now();
    if (auto bytes = presence.take(now); bytes && writer.presence_open())
        writer.submit("presence", *bytes, now);
    auto motor_deadline = Clock::time_point::max();
    if (gamepads.ticking()) {
        auto changes = gamepads.poll(now, now >= next_repeat);
        motor_deadline = changes.motor_deadline;
        pad_changes(std::move(changes));
        if (now >= next_repeat || next_repeat == Clock::time_point::max())
            next_repeat = now + Gamepads::period;
    } else
        next_repeat = Clock::time_point::max();
    // Yield to control and media between batches when pasting long text.
    for (unsigned n = 0; n < 128 && !reliable.empty(); ++n) {
        auto &[message, created] = reliable.front();
        auto accepted = message.channel.label == "control"
                            ? writer.submit_owned_control(message.data, created)
                            : writer.submit(message.channel.label, message.data, created);
        if (accepted != Admission::Accepted)
            break;
        reliable.pop_front();
    }
    if (pointer_record) {
        auto &[message, created] = *pointer_record;
        writer.submit(message.channel.label, message.data, created);
        pointer_record.reset();
    }
    // Send arrival on the reliable control channel before any sample.
    if (reliable.empty())
        for (auto &record : states)
            if (record) {
                auto &[message, created] = *record;
                writer.submit_gamepad(message.slot, message.data, created);
                record.reset();
            }
    // A resumed login can drain control messages before the host announces
    // its new tracks. Keep the requested pauses until those indices exist.
    std::bitset<max_displays> changes;
    if (!host_displays.empty()) {
        changes = paused ^ reported_pauses;
        reported_pauses = paused;
    }
    return {std::exchange(keyframes, {}),
            paused,
            changes,
            uint32_t(host_displays.size()),
            std::exchange(release_pending, false),
            std::exchange(acquire_pending, false),
            std::exchange(logs, false),
            std::exchange(remove_pending, false),
            std::min({motor_deadline, next_repeat, presence.deadline()}),
            std::exchange(stop_motors, {})};
}
} // namespace arc::client
