// SPDX-License-Identifier: MPL-2.0
// Watches the desktop for the clients and the service.
#pragma once
#include "desktoparc.pb.h"
#include "local_input.hpp"
#include <exception>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>

namespace arc::console {
struct CursorState {
    // Windows also stops to draw the cursor for touch and pen input. Then it is
    // suppressed and does not count as hidden.
    bool hidden, suppressed;
    // An app keeps it inside a part of the virtual desktop.
    bool confined, button_down;
};
struct DesktopState {
    // Empty while Windows does not tell
    std::optional<desktoparc::v1::DesktopChanged> desktop;
    std::optional<CursorState> cursor;
    desktoparc::v1::LockKeys locks;
    std::optional<LocalInput> local;
};
#ifdef _WIN32
DesktopState desktop_state();
#endif

// When input from the client last went in. All times are in microseconds.
struct InputTimes {
    uint64_t pointer, key;
};
// A client captures its mouse while a game on the host confines or hides the
// cursor.
class CaptureDetector {
    bool hidden = false, hidden_by_game = false, capturing = false;
    std::optional<uint64_t> free_since, confined_since;

  public:
    desktoparc::v1::CaptureHint update(const CursorState &cursor, InputTimes input, uint64_t now);
};

// Reports what changed.
class DesktopWatch {
    using Event = desktoparc::v1::AgentEvent;
    std::function<void(Event)> publish;
    CaptureDetector detector;
    std::string desktop, locks, hint;
    std::optional<uint32_t> local_tick;

  public:
    explicit DesktopWatch(std::function<void(Event)> publish) : publish(std::move(publish)) {}
    void update(const DesktopState &state, InputTimes input, uint64_t now);
};
} // namespace arc::console
