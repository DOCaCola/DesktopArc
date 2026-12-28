// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "desktoparc.pb.h"
#include <utility>
#include <bitset>
#include <mutex>
#include <windows.h>

namespace arc::agent {
// Track physical keyboard packets only. An injected remote hotkey must
// not tear down the desktop, and F12 is reserved by RegisterHotKey.
class RestoreKeys {
    std::mutex mutex;
    std::bitset<256> required, down;
    bool active = false;
  public:
    void configure(const desktoparc::v1::LocalRestoreShortcut &shortcut) {
        std::lock_guard lock(mutex);
        required.reset();
        for (auto key : shortcut.virtual_keys())
            if (key && key < required.size())
                required.set(key);
        down.reset();
        active = false;
    }
    bool pressed(HRAWINPUT input) {
        RAWINPUT raw{};
        UINT size = sizeof raw;
        if (GetRawInputData(input, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) == UINT(-1) ||
            raw.header.dwType != RIM_TYPEKEYBOARD || !raw.header.hDevice || raw.data.keyboard.VKey >= 255)
            return false;
        return transition(uint8_t(raw.data.keyboard.VKey), !(raw.data.keyboard.Flags & RI_KEY_BREAK));
    }
    bool transition(uint8_t key, bool pressed) {
        std::lock_guard lock(mutex);
        if (!required.test(key))
            return false;
        down.set(key, pressed);
        const bool held = required.any() && (down & required) == required;
        return !std::exchange(active, held) && held;
    }
};
} // namespace arc::agent
