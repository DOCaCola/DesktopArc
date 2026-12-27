// SPDX-License-Identifier: MPL-2.0
#include "hints.hpp"
#include <iostream>
#include <source_location>
#include <vector>

namespace {
using namespace arc::console;
namespace pb = desktoparc::v1;
constexpr uint64_t ms = 1000;
void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("hint assertion at line " + std::to_string(where.line()));
}
constexpr CursorState shown{false, false, false, false}, hidden{true, false, false, false},
    confined{false, false, true, false}, dragging{false, false, true, true};

void hidden_cursor() {
    CaptureDetector game;
    uint64_t now = 10'000 * ms;
    check(!game.update(shown, {0, 0}, now).capture());
    // A click half a second ago made the game hide the cursor.
    const InputTimes click{now, 0};
    now += 500 * ms;
    auto hint = game.update(hidden, click, now);
    check(hint.capture() && hint.cursor_hidden() && !hint.cursor_confined());
    now += 60'000 * ms;
    check(game.update(hidden, click, now).capture());
    // It shows up for a moment only.
    check(game.update(shown, click, now).capture());
    now += 199 * ms;
    check(game.update(shown, click, now).capture());
    check(game.update(hidden, click, now).capture());
    check(game.update(shown, click, now).capture());
    now += 200 * ms;
    check(!game.update(shown, click, now).capture());

    // An editor hides it for typed text, and an old click does not count.
    CaptureDetector editor;
    check(!editor.update(hidden, {now, now + 1}, now + 2).capture());
    CaptureDetector late;
    check(!late.update(hidden, {now, 0}, now + 1001 * ms).capture());
}
void confined_cursor() {
    CaptureDetector game;
    uint64_t now = 10'000 * ms;
    // Moving a window
    check(!game.update(dragging, {0, 0}, now).capture());
    now += 1000 * ms;
    check(!game.update(dragging, {0, 0}, now).capture());
    check(!game.update(confined, {0, 0}, now).capture());
    now += 149 * ms;
    check(!game.update(confined, {0, 0}, now).capture());
    now += 1 * ms;
    auto hint = game.update(confined, {0, 0}, now);
    check(hint.capture() && hint.cursor_confined());
    // A click in the game does not end the capture.
    check(game.update(dragging, {0, 0}, now).capture());
    check(game.update(shown, {0, 0}, now).capture());
    now += 200 * ms;
    check(!game.update(shown, {0, 0}, now).capture());
}
void changes() {
    std::vector<pb::AgentEvent> events;
    DesktopWatch watch([&](pb::AgentEvent event) { events.push_back(std::move(event)); });
    DesktopState state;
    state.desktop.emplace();
    state.desktop->set_desktop_name("Default");
    state.cursor = shown;
    state.local = LocalInput{0xffffff00, 40};
    auto update = [&] {
        events.clear();
        watch.update(state, {0, 0}, 0);
        return events.size();
    };
    check(update() == 4);
    check(events[0].desktop_changed().desktop_name() == "Default" && events[1].has_capture_hint());
    check(events[2].has_lock_keys() && events[3].local_input_age_ms() == 40);
    check(update() == 0);
    state.locks.set_num_lock(true);
    state.desktop->set_secure(true);
    check(update() == 2 && events[0].desktop_changed().secure() && events[1].lock_keys().num_lock());
    state.locks.set_num_lock(false);
    state.desktop.reset();
    check(update() == 1 && !events[0].lock_keys().num_lock());

    // The tick count wraps around. Reports are a second apart.
    state.local->tick += 999;
    check(update() == 0);
    ++state.local->tick;
    check(update() == 1 && events[0].has_local_input_age_ms());
    state.local->tick -= 500;
    check(update() == 0);
    state.local.reset();
    state.cursor.reset();
    check(update() == 0);
}
} // namespace
int main() try {
    hidden_cursor();
    confined_cursor();
    changes();
    std::cout << "Desktop changes and captured mouse passed\n";
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
