// SPDX-License-Identifier: MPL-2.0

import Carbon.HIToolbox

/// The Mac's own keyboard.
enum MacKeyboard {
    /// The HID usage of a key code, which depends on whether the keyboard
    /// is ISO, because macOS swaps two key codes on ISO keyboards.
    static func usage(forKeyCode keyCode: UInt16) -> UInt16? {
        let isoKeyboard = KBGetLayoutType(Int16(LMGetKbdType())) == PhysicalKeyboardLayoutType(kKeyboardISO)
        return macKeyUsage(keyCode: keyCode, isoKeyboard: isoKeyboard)
    }
}
