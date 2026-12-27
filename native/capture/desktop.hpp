// SPDX-License-Identifier: MPL-2.0
// Windows switches the input desktop for UAC prompts, the lock screen and
// sign-in. A thread only captures and injects input on the desktop that it is
// attached to.
#pragma once
#include <string>

namespace arc::capture {
struct Desktop {
    std::wstring name;
    // The desktop of the lock screen, sign-in and UAC prompts, or of the
    // screen saver. The clipboard is not shared there.
    bool secure() const;
    bool operator==(const Desktop &) const = default;
};
Desktop input_desktop();
// Attaches the calling thread, which keeps the desktop open until the next
// call. A thread with windows or hooks cannot switch, so only the threads for
// capture and input call this.
Desktop attach_to_input_desktop();
} // namespace arc::capture
