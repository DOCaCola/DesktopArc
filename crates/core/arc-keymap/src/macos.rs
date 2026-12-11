// SPDX-License-Identifier: MPL-2.0

//! Translation from macOS virtual key codes, as `NSEvent.keyCode` and
//! `CGEvent` report them, to HID usages, design documents 05 and 11.

/// Key code of the key left of 1 on ANSI keyboards, `kVK_ANSI_Grave`.
const GRAVE_KEY_CODE: u16 = 0x32;
/// Key code of the extra key of ISO keyboards, `kVK_ISO_Section`.
const SECTION_KEY_CODE: u16 = 0x0A;

/// Returns the keyboard page usage of a macOS virtual key code, or `None` for
/// codes without a usage, such as the Fn key.
///
/// Apple ISO keyboards, such as the German layout, report the key left of 1
/// and the key right of the left Shift key with each other's codes compared
/// with PC keyboards. Pass `iso_keyboard` as true when macOS reports an ISO
/// keyboard type, so both keys keep their physical position on the host.
pub fn usage_for_key_code(key_code: u16, iso_keyboard: bool) -> Option<u16> {
    match key_code {
        GRAVE_KEY_CODE if iso_keyboard => Some(0x64),
        SECTION_KEY_CODE if iso_keyboard => Some(0x35),
        _ => ansi_usage(key_code),
    }
}

fn ansi_usage(key_code: u16) -> Option<u16> {
    let usage = match key_code {
        // Letters, in key code order.
        0x00 => 0x04, // A
        0x01 => 0x16, // S
        0x02 => 0x07, // D
        0x03 => 0x09, // F
        0x04 => 0x0B, // H
        0x05 => 0x0A, // G
        0x06 => 0x1D, // Z
        0x07 => 0x1B, // X
        0x08 => 0x06, // C
        0x09 => 0x19, // V
        SECTION_KEY_CODE => 0x64,
        0x0B => 0x05, // B
        0x0C => 0x14, // Q
        0x0D => 0x1A, // W
        0x0E => 0x08, // E
        0x0F => 0x15, // R
        0x10 => 0x1C, // Y
        0x11 => 0x17, // T
        0x12 => 0x1E, // 1
        0x13 => 0x1F, // 2
        0x14 => 0x20, // 3
        0x15 => 0x21, // 4
        0x16 => 0x23, // 6
        0x17 => 0x22, // 5
        0x18 => 0x2E, // = and +
        0x19 => 0x26, // 9
        0x1A => 0x24, // 7
        0x1B => 0x2D, // - and _
        0x1C => 0x25, // 8
        0x1D => 0x27, // 0
        0x1E => 0x30, // ]
        0x1F => 0x12, // O
        0x20 => 0x18, // U
        0x21 => 0x2F, // [
        0x22 => 0x0C, // I
        0x23 => 0x13, // P
        0x24 => 0x28, // Return
        0x25 => 0x0F, // L
        0x26 => 0x0D, // J
        0x27 => 0x34, // '
        0x28 => 0x0E, // K
        0x29 => 0x33, // ;
        // Backslash, which ISO keyboards place left of Return. Windows hosts
        // give it the same scan code as Non-US #.
        0x2A => 0x31,
        0x2B => 0x36, // ,
        0x2C => 0x38, // /
        0x2D => 0x11, // N
        0x2E => 0x10, // M
        0x2F => 0x37, // .
        0x30 => 0x2B, // Tab
        0x31 => 0x2C, // Space
        GRAVE_KEY_CODE => 0x35,
        0x33 => 0x2A, // Delete, which is Backspace on PC keyboards
        0x35 => 0x29, // Escape
        // Modifiers. Command shares its usage with the Windows key and
        // Option with Alt.
        0x36 => 0xE7, // Right Command
        0x37 => 0xE3, // Command
        0x38 => 0xE1, // Shift
        0x39 => 0x39, // Caps Lock
        0x3A => 0xE2, // Option
        0x3B => 0xE0, // Control
        0x3C => 0xE5, // Right Shift
        0x3D => 0xE6, // Right Option
        0x3E => 0xE4, // Right Control
        0x40 => 0x6C, // F17
        0x41 => 0x63, // Keypad .
        0x43 => 0x55, // Keypad *
        0x45 => 0x57, // Keypad +
        // The Clear key of full-size Apple keypads carries the usage of Num Lock.
        0x47 => 0x53,
        0x48 => 0x80, // Volume Up
        0x49 => 0x81, // Volume Down
        0x4A => 0x7F, // Mute
        0x4B => 0x54, // Keypad /
        0x4C => 0x58, // Keypad Enter
        0x4E => 0x56, // Keypad -
        0x4F => 0x6D, // F18
        0x50 => 0x6E, // F19
        0x51 => 0x67, // Keypad =
        0x52 => 0x62, // Keypad 0
        0x53 => 0x59, // Keypad 1
        0x54 => 0x5A, // Keypad 2
        0x55 => 0x5B, // Keypad 3
        0x56 => 0x5C, // Keypad 4
        0x57 => 0x5D, // Keypad 5
        0x58 => 0x5E, // Keypad 6
        0x59 => 0x5F, // Keypad 7
        0x5A => 0x6F, // F20
        0x5B => 0x60, // Keypad 8
        0x5C => 0x61, // Keypad 9
        // Keys of Japanese keyboards.
        0x5D => 0x89, // Yen, International 3
        0x5E => 0x87, // Underscore, International 1
        0x5F => 0x85, // Keypad comma
        0x66 => 0x91, // Eisu, LANG2
        0x68 => 0x90, // Kana, LANG1
        0x60 => 0x3E, // F5
        0x61 => 0x3F, // F6
        0x62 => 0x40, // F7
        0x63 => 0x3C, // F3
        0x64 => 0x41, // F8
        0x65 => 0x42, // F9
        0x67 => 0x44, // F11
        0x69 => 0x68, // F13
        0x6A => 0x6B, // F16
        0x6B => 0x69, // F14
        0x6D => 0x43, // F10
        0x6E => 0x65, // Contextual menu, the Application key of PC keyboards
        0x6F => 0x45, // F12
        0x71 => 0x6A, // F15
        // Help sits where PC keyboards have Insert and sends its usage.
        0x72 => 0x49,
        0x73 => 0x4A, // Home
        0x74 => 0x4B, // Page Up
        0x75 => 0x4C, // Forward Delete
        0x76 => 0x3D, // F4
        0x77 => 0x4D, // End
        0x78 => 0x3B, // F2
        0x79 => 0x4E, // Page Down
        0x7A => 0x3A, // F1
        0x7B => 0x50, // Left Arrow
        0x7C => 0x4F, // Right Arrow
        0x7D => 0x51, // Down Arrow
        0x7E => 0x52, // Up Arrow
        _ => return None,
    };
    Some(usage)
}

#[cfg(test)]
mod tests {
    use std::collections::HashMap;

    use super::*;
    use crate::usage;

    #[test]
    fn no_two_key_codes_share_a_usage() {
        for iso_keyboard in [false, true] {
            let mut key_code_for_usage: HashMap<u16, u16> = HashMap::new();
            for key_code in 0..=0x7Fu16 {
                if let Some(usage) = usage_for_key_code(key_code, iso_keyboard)
                    && let Some(previous) = key_code_for_usage.insert(usage, key_code)
                {
                    panic!("key codes {previous:#04X} and {key_code:#04X} both map to usage {usage:#04X}");
                }
            }
        }
    }

    #[test]
    fn every_usage_a_windows_host_injects_has_a_scan_code() {
        let japanese_only = [0x85, 0x90, 0x91];
        for key_code in 0..=0x7Fu16 {
            if let Some(usage) = usage_for_key_code(key_code, false)
                && !japanese_only.contains(&usage)
            {
                assert!(crate::windows::key_for_usage(usage).is_some(), "usage {usage:#04X}");
            }
        }
    }

    #[test]
    fn iso_keyboards_swap_the_grave_and_section_keys() {
        assert_eq!(usage_for_key_code(GRAVE_KEY_CODE, false), Some(0x35));
        assert_eq!(usage_for_key_code(SECTION_KEY_CODE, false), Some(usage::NON_US_BACKSLASH));
        assert_eq!(usage_for_key_code(GRAVE_KEY_CODE, true), Some(usage::NON_US_BACKSLASH));
        assert_eq!(usage_for_key_code(SECTION_KEY_CODE, true), Some(0x35));
    }

    #[test]
    fn named_keys_map_to_their_usages() {
        let cases = [
            (0x00, usage::A),
            (0x06, usage::Z),
            (0x12, usage::DIGIT_1),
            (0x1D, usage::DIGIT_0),
            (0x24, usage::ENTER),
            (0x35, usage::ESCAPE),
            (0x33, usage::BACKSPACE),
            (0x75, usage::DELETE),
            (0x7A, usage::F1),
            (0x6F, usage::F12),
            (0x69, usage::F13),
            (0x47, usage::NUM_LOCK),
            (0x37, usage::LEFT_GUI),
            (0x3A, usage::LEFT_ALT),
            (0x3D, usage::RIGHT_ALT),
            (0x6E, usage::APPLICATION),
            (0x4A, usage::MUTE),
        ];
        for (key_code, usage) in cases {
            assert_eq!(usage_for_key_code(key_code, false), Some(usage), "key code {key_code:#04X}");
        }
        assert_eq!(usage_for_key_code(0x3F, false), None, "Fn has no usage");
    }
}
