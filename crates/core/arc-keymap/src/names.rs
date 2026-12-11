// SPDX-License-Identifier: MPL-2.0

//! Names of keyboard keys by HID usage, for the key remapping editor of
//! both clients, design document 11.
//!
//! Keys carry the labels of a US keyboard of the given platform, so the
//! same usage reads "Left Option" for a Mac and "Left Alt" for Windows.

use crate::profile::Platform;
use crate::usage::*;

const LETTERS: [&str; 26] = [
    "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M", "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W",
    "X", "Y", "Z",
];
const DIGITS: [&str; 10] = ["1", "2", "3", "4", "5", "6", "7", "8", "9", "0"];
const FUNCTION_KEYS: [&str; 24] = [
    "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12", "F13", "F14", "F15", "F16", "F17",
    "F18", "F19", "F20", "F21", "F22", "F23", "F24",
];
const KEYPAD_DIGITS: [&str; 10] = [
    "Keypad 1", "Keypad 2", "Keypad 3", "Keypad 4", "Keypad 5", "Keypad 6", "Keypad 7", "Keypad 8", "Keypad 9",
    "Keypad 0",
];

/// The name of the key with this usage on the keyboards of a platform, or
/// None for usages that DesktopArc does not offer.
pub fn key_name(usage: u16, platform: Platform) -> Option<&'static str> {
    let mac = platform == Platform::Mac;
    let name = match usage {
        A..=Z => LETTERS[usize::from(usage - A)],
        DIGIT_1..=DIGIT_0 => DIGITS[usize::from(usage - DIGIT_1)],
        ENTER if mac => "Return",
        ENTER => "Enter",
        ESCAPE => "Esc",
        BACKSPACE if mac => "Delete",
        BACKSPACE => "Backspace",
        TAB => "Tab",
        SPACE => "Space",
        MINUS => "-",
        EQUALS => "=",
        LEFT_BRACKET => "[",
        RIGHT_BRACKET => "]",
        BACKSLASH => "\\",
        NON_US_HASH => "Non-US #",
        SEMICOLON => ";",
        APOSTROPHE => "'",
        GRAVE => "`",
        COMMA => ",",
        PERIOD => ".",
        SLASH => "/",
        CAPS_LOCK => "Caps Lock",
        F1..=F12 => FUNCTION_KEYS[usize::from(usage - F1)],
        F13..=F24 => FUNCTION_KEYS[usize::from(usage - F13) + 12],
        PRINT_SCREEN => "Print Screen",
        SCROLL_LOCK => "Scroll Lock",
        PAUSE => "Pause",
        INSERT => "Insert",
        HOME => "Home",
        PAGE_UP => "Page Up",
        DELETE if mac => "Forward Delete",
        DELETE => "Delete",
        END => "End",
        PAGE_DOWN => "Page Down",
        RIGHT_ARROW => "Right Arrow",
        LEFT_ARROW => "Left Arrow",
        DOWN_ARROW => "Down Arrow",
        UP_ARROW => "Up Arrow",
        // Full-size Apple keypads carry Clear where PC keypads have Num Lock.
        NUM_LOCK if mac => "Clear",
        NUM_LOCK => "Num Lock",
        KEYPAD_SLASH => "Keypad /",
        KEYPAD_ASTERISK => "Keypad *",
        KEYPAD_MINUS => "Keypad -",
        KEYPAD_PLUS => "Keypad +",
        KEYPAD_ENTER => "Keypad Enter",
        KEYPAD_1..=KEYPAD_0 => KEYPAD_DIGITS[usize::from(usage - KEYPAD_1)],
        KEYPAD_PERIOD => "Keypad .",
        NON_US_BACKSLASH => "Non-US \\",
        APPLICATION => "Menu",
        KEYPAD_EQUALS => "Keypad =",
        MUTE => "Mute",
        VOLUME_UP => "Volume Up",
        VOLUME_DOWN => "Volume Down",
        LEFT_CTRL if mac => "Left Control",
        LEFT_CTRL => "Left Ctrl",
        LEFT_SHIFT => "Left Shift",
        LEFT_ALT if mac => "Left Option",
        LEFT_ALT => "Left Alt",
        LEFT_GUI if mac => "Left Command",
        LEFT_GUI => "Left Win",
        RIGHT_CTRL if mac => "Right Control",
        RIGHT_CTRL => "Right Ctrl",
        RIGHT_SHIFT => "Right Shift",
        RIGHT_ALT if mac => "Right Option",
        RIGHT_ALT => "Right Alt",
        RIGHT_GUI if mac => "Right Command",
        RIGHT_GUI => "Right Win",
        _ => return None,
    };
    Some(name)
}

/// Every key the remapping editor offers as a target, in usage order. It
/// includes keys that Mac keyboards lack, such as Insert and Print Screen.
pub fn remap_target_keys() -> Vec<u16> {
    (A..=VOLUME_DOWN)
        .chain(LEFT_CTRL..=RIGHT_GUI)
        .filter(|&usage| key_name(usage, Platform::Windows).is_some())
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ranges_name_their_first_and_last_keys() {
        assert_eq!(key_name(A, Platform::Windows), Some("A"));
        assert_eq!(key_name(Z, Platform::Windows), Some("Z"));
        assert_eq!(key_name(DIGIT_1, Platform::Windows), Some("1"));
        assert_eq!(key_name(DIGIT_0, Platform::Windows), Some("0"));
        assert_eq!(key_name(F12, Platform::Windows), Some("F12"));
        assert_eq!(key_name(F13, Platform::Windows), Some("F13"));
        assert_eq!(key_name(F24, Platform::Windows), Some("F24"));
        assert_eq!(key_name(KEYPAD_1, Platform::Windows), Some("Keypad 1"));
        assert_eq!(key_name(KEYPAD_0, Platform::Windows), Some("Keypad 0"));
    }

    #[test]
    fn modifiers_follow_the_platform() {
        assert_eq!(key_name(LEFT_ALT, Platform::Mac), Some("Left Option"));
        assert_eq!(key_name(LEFT_ALT, Platform::Windows), Some("Left Alt"));
        assert_eq!(key_name(RIGHT_GUI, Platform::Mac), Some("Right Command"));
        assert_eq!(key_name(RIGHT_GUI, Platform::Windows), Some("Right Win"));
        assert_eq!(key_name(BACKSPACE, Platform::Mac), Some("Delete"));
        assert_eq!(key_name(DELETE, Platform::Mac), Some("Forward Delete"));
    }

    #[test]
    fn both_platforms_name_the_same_keys() {
        for usage in 0..=u16::from(u8::MAX) {
            assert_eq!(
                key_name(usage, Platform::Mac).is_some(),
                key_name(usage, Platform::Windows).is_some(),
                "{usage:#x}"
            );
        }
    }

    #[test]
    fn targets_include_keys_that_mac_keyboards_lack() {
        let targets = remap_target_keys();
        for usage in [INSERT, PRINT_SCREEN, PAUSE, SCROLL_LOCK, APPLICATION, F13, F24, KEYPAD_0, LEFT_GUI, RIGHT_GUI] {
            assert!(targets.contains(&usage), "{usage:#x}");
        }
        assert!(!targets.contains(&0x01));
        assert!(targets.windows(2).all(|pair| pair[0] < pair[1]));
    }
}
