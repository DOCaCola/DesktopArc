// SPDX-License-Identifier: MPL-2.0
#include "hints.hpp"
#include <utility>

namespace arc::console {
namespace pb = desktoparc::v1;
namespace {
// Games hide the cursor on a click or on focus, so soon after pointer input.
constexpr uint64_t game_hides_us = 1'000'000;
// A cursor that hides again right away continues the capture.
constexpr uint64_t release_us = 200'000;
// Windows confines the cursor while someone moves a window, and apps do for a
// drag. Both end with the button.
constexpr uint64_t settle_us = 150'000;
// At most one report of local input per second
constexpr int32_t local_report_ms = 1000;

template <typename T> bool changed(std::string &last, const T &value) {
    // An empty message has an empty encoding. The mark tells it from no value.
    auto snapshot = value.SerializeAsString() + '.';
    return std::exchange(last, snapshot) != snapshot;
}
} // namespace

pb::CaptureHint CaptureDetector::update(const CursorState &cursor, InputTimes input, uint64_t now) {
    if (!cursor.hidden)
        hidden_by_game = false;
    else if (!hidden)
        // Many apps hide it while someone types.
        hidden_by_game = capturing || (now <= input.pointer + game_hides_us && input.key < input.pointer);
    hidden = cursor.hidden;

    if (!cursor.confined || cursor.button_down)
        confined_since.reset();
    else if (!confined_since)
        confined_since = now;
    const bool settled = confined_since && now - *confined_since >= settle_us;
    if (hidden_by_game || settled || (cursor.confined && capturing)) {
        capturing = true;
        free_since.reset();
    } else if (capturing) {
        if (!free_since)
            free_since = now;
        if (now - *free_since >= release_us) {
            capturing = false;
            free_since.reset();
        }
    }
    pb::CaptureHint hint;
    hint.set_capture(capturing);
    hint.set_cursor_confined(cursor.confined);
    hint.set_cursor_hidden(cursor.hidden);
    return hint;
}
void DesktopWatch::update(const DesktopState &state, InputTimes input, uint64_t now) {
    if (state.desktop && changed(desktop, *state.desktop)) {
        Event event;
        *event.mutable_desktop_changed() = *state.desktop;
        publish(std::move(event));
    }
    if (state.cursor) {
        auto current = detector.update(*state.cursor, input, now);
        if (changed(hint, current)) {
            Event event;
            *event.mutable_capture_hint() = std::move(current);
            publish(std::move(event));
        }
    }
    if (changed(locks, state.locks)) {
        Event event;
        *event.mutable_lock_keys() = state.locks;
        publish(std::move(event));
    }
    if (state.local && (!local_tick || int32_t(state.local->tick - *local_tick) >= local_report_ms)) {
        Event event;
        event.set_local_input_age_ms(state.local->age_ms);
        publish(std::move(event));
        local_tick = state.local->tick;
    }
}
} // namespace arc::console
