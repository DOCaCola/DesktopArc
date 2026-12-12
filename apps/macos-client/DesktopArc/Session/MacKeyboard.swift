// SPDX-License-Identifier: MPL-2.0

import AppKit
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

/// Characters that keys type with the Mac's current keyboard layout. It
/// follows dead keys from one press to the next as the layout does, so a
/// key after an accent key types the composed character.
struct MacKeyTranslator {
    private var deadKeyState: UInt32 = 0

    /// Whether a key-down types the characters, composed with a pending
    /// dead key or on its own. Events that other software posts carry the
    /// key's own characters even after a dead key. An input source without
    /// key layout data types whatever its keys report.
    mutating func keyTypes(_ characters: String, keyCode: UInt16, flags: NSEvent.ModifierFlags) -> Bool {
        let source = TISCopyCurrentKeyboardLayoutInputSource().takeRetainedValue()
        guard let layoutData = TISGetInputSourceProperty(source, kTISPropertyUnicodeKeyLayoutData) else {
            return true
        }
        let layout = Unmanaged<CFData>.fromOpaque(layoutData).takeUnretainedValue() as Data
        // UCKeyTranslate takes the Carbon modifier bits shifted down by 8.
        var modifiers = 0
        if flags.contains(.shift) { modifiers |= shiftKey }
        if flags.contains(.capsLock) { modifiers |= alphaLock }
        if flags.contains(.option) { modifiers |= optionKey }
        func translate(options: Int, state: inout UInt32) -> String {
            var length = 0
            var units = [UniChar](repeating: 0, count: 16)
            layout.withUnsafeBytes { bytes in
                _ = UCKeyTranslate(
                    bytes.baseAddress!.assumingMemoryBound(to: UCKeyboardLayout.self),
                    keyCode,
                    UInt16(kUCKeyActionDown),
                    UInt32(modifiers >> 8) & 0xFF,
                    UInt32(LMGetKbdType()),
                    OptionBits(options),
                    &state,
                    units.count,
                    &length,
                    &units
                )
            }
            return String(utf16CodeUnits: units, count: length)
        }
        let composed = translate(options: 0, state: &deadKeyState)
        var noDeadKeyState: UInt32 = 0
        let own = translate(options: 1 << kUCKeyTranslateNoDeadKeysBit, state: &noDeadKeyState)
        return characters == composed || characters == own
    }
}
