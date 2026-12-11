// SPDX-License-Identifier: MPL-2.0

//! Translation from HID usages to Windows set 1 scan codes.

/// How a Windows host injects a key.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum WindowsKey {
    /// Injected with `KEYEVENTF_SCANCODE`, plus `KEYEVENTF_EXTENDEDKEY` for E0-prefixed keys.
    Scan { code: u16, extended: bool },
    /// Keys without a usable scan code, such as Pause and the media keys, go
    /// in as virtual keys.
    VirtualKey(u16),
}

const fn scan(code: u16) -> Option<WindowsKey> {
    Some(WindowsKey::Scan { code, extended: false })
}

const fn extended(code: u16) -> Option<WindowsKey> {
    Some(WindowsKey::Scan { code, extended: true })
}

const VK_PAUSE: u16 = 0x13;
const VK_VOLUME_MUTE: u16 = 0xAD;
const VK_VOLUME_DOWN: u16 = 0xAE;
const VK_VOLUME_UP: u16 = 0xAF;

/// Returns the Windows key for a keyboard page usage, or `None` for usages a
/// Windows host cannot inject.
pub fn key_for_usage(usage: u16) -> Option<WindowsKey> {
    match usage {
        // Letters a to z.
        0x04 => scan(0x1E),
        0x05 => scan(0x30),
        0x06 => scan(0x2E),
        0x07 => scan(0x20),
        0x08 => scan(0x12),
        0x09 => scan(0x21),
        0x0A => scan(0x22),
        0x0B => scan(0x23),
        0x0C => scan(0x17),
        0x0D => scan(0x24),
        0x0E => scan(0x25),
        0x0F => scan(0x26),
        0x10 => scan(0x32),
        0x11 => scan(0x31),
        0x12 => scan(0x18),
        0x13 => scan(0x19),
        0x14 => scan(0x10),
        0x15 => scan(0x13),
        0x16 => scan(0x1F),
        0x17 => scan(0x14),
        0x18 => scan(0x16),
        0x19 => scan(0x2F),
        0x1A => scan(0x11),
        0x1B => scan(0x2D),
        0x1C => scan(0x15),
        0x1D => scan(0x2C),
        // Digits 1 to 9 and 0.
        0x1E..=0x26 => scan(usage - 0x1E + 0x02),
        0x27 => scan(0x0B),
        0x28 => scan(0x1C),
        0x29 => scan(0x01),
        0x2A => scan(0x0E),
        0x2B => scan(0x0F),
        0x2C => scan(0x39),
        0x2D => scan(0x0C),
        0x2E => scan(0x0D),
        0x2F => scan(0x1A),
        0x30 => scan(0x1B),
        0x31 => scan(0x2B),
        // Non-US # shares the scan code of backslash.
        0x32 => scan(0x2B),
        0x33 => scan(0x27),
        0x34 => scan(0x28),
        0x35 => scan(0x29),
        0x36 => scan(0x33),
        0x37 => scan(0x34),
        0x38 => scan(0x35),
        0x39 => scan(0x3A),
        // F1 to F10.
        0x3A..=0x43 => scan(usage - 0x3A + 0x3B),
        0x44 => scan(0x57),
        0x45 => scan(0x58),
        0x46 => extended(0x37),
        0x47 => scan(0x46),
        0x48 => Some(WindowsKey::VirtualKey(VK_PAUSE)),
        0x49 => extended(0x52),
        0x4A => extended(0x47),
        0x4B => extended(0x49),
        0x4C => extended(0x53),
        0x4D => extended(0x4F),
        0x4E => extended(0x51),
        0x4F => extended(0x4D),
        0x50 => extended(0x4B),
        0x51 => extended(0x50),
        0x52 => extended(0x48),
        // Windows treats Num Lock as an extended key.
        0x53 => extended(0x45),
        0x54 => extended(0x35),
        0x55 => scan(0x37),
        0x56 => scan(0x4A),
        0x57 => scan(0x4E),
        0x58 => extended(0x1C),
        0x59 => scan(0x4F),
        0x5A => scan(0x50),
        0x5B => scan(0x51),
        0x5C => scan(0x4B),
        0x5D => scan(0x4C),
        0x5E => scan(0x4D),
        0x5F => scan(0x47),
        0x60 => scan(0x48),
        0x61 => scan(0x49),
        0x62 => scan(0x52),
        0x63 => scan(0x53),
        0x64 => scan(0x56),
        0x65 => extended(0x5D),
        0x67 => scan(0x59),
        // F13 to F23, then F24.
        0x68..=0x72 => scan(usage - 0x68 + 0x64),
        0x73 => scan(0x76),
        0x7F => Some(WindowsKey::VirtualKey(VK_VOLUME_MUTE)),
        0x80 => Some(WindowsKey::VirtualKey(VK_VOLUME_UP)),
        0x81 => Some(WindowsKey::VirtualKey(VK_VOLUME_DOWN)),
        // International keys of Japanese and Brazilian keyboards.
        0x87 => scan(0x73),
        0x88 => scan(0x70),
        0x89 => scan(0x7D),
        0x8A => scan(0x79),
        0x8B => scan(0x7B),
        // Modifiers.
        0xE0 => scan(0x1D),
        0xE1 => scan(0x2A),
        0xE2 => scan(0x38),
        0xE3 => extended(0x5B),
        0xE4 => extended(0x1D),
        0xE5 => scan(0x36),
        0xE6 => extended(0x38),
        0xE7 => extended(0x5C),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use std::collections::HashMap;

    use super::*;
    use crate::usage;

    /// Builds the reverse table a client or a Mac host needs to turn Windows
    /// keys back into usages, and checks every usage comes back to itself.
    #[test]
    fn every_usage_round_trips() {
        let mut usage_for_key: HashMap<WindowsKey, u16> = HashMap::new();
        for usage in 0..=0xFFu16 {
            // Non-US # deliberately shares the scan code of backslash.
            if usage == 0x32 {
                continue;
            }
            if let Some(key) = key_for_usage(usage)
                && let Some(previous) = usage_for_key.insert(key, usage)
            {
                panic!("usages {previous:#04X} and {usage:#04X} both map to {key:?}");
            }
        }
        for (key, usage) in &usage_for_key {
            assert_eq!(key_for_usage(*usage), Some(*key));
        }
        assert_eq!(key_for_usage(0x32), key_for_usage(0x31));
    }

    #[test]
    fn named_keys_map_to_their_scan_codes() {
        let cases = [
            (usage::A, WindowsKey::Scan { code: 0x1E, extended: false }),
            (usage::Z, WindowsKey::Scan { code: 0x2C, extended: false }),
            (usage::DIGIT_1, WindowsKey::Scan { code: 0x02, extended: false }),
            (usage::DIGIT_0, WindowsKey::Scan { code: 0x0B, extended: false }),
            (usage::F1, WindowsKey::Scan { code: 0x3B, extended: false }),
            (usage::F12, WindowsKey::Scan { code: 0x58, extended: false }),
            (usage::F13, WindowsKey::Scan { code: 0x64, extended: false }),
            (usage::F24, WindowsKey::Scan { code: 0x76, extended: false }),
            (usage::PRINT_SCREEN, WindowsKey::Scan { code: 0x37, extended: true }),
            (usage::NUM_LOCK, WindowsKey::Scan { code: 0x45, extended: true }),
            (usage::DELETE, WindowsKey::Scan { code: 0x53, extended: true }),
            (usage::RIGHT_ALT, WindowsKey::Scan { code: 0x38, extended: true }),
            (usage::LEFT_GUI, WindowsKey::Scan { code: 0x5B, extended: true }),
            (usage::PAUSE, WindowsKey::VirtualKey(VK_PAUSE)),
        ];
        for (usage, key) in cases {
            assert_eq!(key_for_usage(usage), Some(key), "usage {usage:#04X}");
        }
    }
}
