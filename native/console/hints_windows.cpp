// SPDX-License-Identifier: MPL-2.0
#include "desktop.hpp"
#include "hints.hpp"
#include <system_error>
#include <windows.h>

namespace arc::console {
namespace {
std::string utf8(const std::wstring &text) {
    std::string result(text.size() * 3, '\0');
    result.resize(size_t(WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), result.data(),
                                             int(result.size()), nullptr, nullptr)));
    return result;
}
bool confined() {
    RECT clip;
    if (!GetClipCursor(&clip))
        return false;
    const auto left = GetSystemMetrics(SM_XVIRTUALSCREEN), top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    return clip.left > left || clip.top > top || clip.right < left + GetSystemMetrics(SM_CXVIRTUALSCREEN) ||
           clip.bottom < top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
}
bool down(int button) {
    return GetAsyncKeyState(button) < 0;
}
} // namespace

DesktopState desktop_state() {
    DesktopState state;
    // The desktop is unavailable for moments while Windows switches it. The next
    // call reads it.
    try {
        auto current = capture::input_desktop();
        state.desktop.emplace();
        state.desktop->set_desktop_name(utf8(current.name));
        state.desktop->set_secure(current.secure());
    } catch (const std::system_error &) {
    }
    CURSORINFO cursor{};
    cursor.cbSize = sizeof(cursor);
    if (GetCursorInfo(&cursor)) {
        const bool suppressed = cursor.flags & CURSOR_SUPPRESSED;
        state.cursor = {!suppressed && !(cursor.flags & CURSOR_SHOWING), suppressed, confined(),
                        down(VK_LBUTTON) || down(VK_RBUTTON) || down(VK_MBUTTON)};
    }
    state.locks = lock_keys();
    state.local = last_local_input();
    return state;
}
} // namespace arc::console
