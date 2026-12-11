// SPDX-License-Identifier: MPL-2.0

//! HID usages from the keyboard page of the USB HID Usage Tables, and their
//! translation to Windows scan codes, design documents 05 and 11.
//!
//! Key records carry HID usages so each key keeps its physical position on
//! every platform. Windows hosts inject scan codes, so the host's keyboard
//! layout decides the character.

pub mod macos;
pub mod names;
pub mod profile;
pub mod send_keys;
pub mod usage;
pub mod windows;

/// Lock keys whose state the host reports to the client.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum LockKey {
    CapsLock,
    NumLock,
    ScrollLock,
}

impl LockKey {
    pub fn usage(self) -> u16 {
        match self {
            LockKey::CapsLock => usage::CAPS_LOCK,
            LockKey::NumLock => usage::NUM_LOCK,
            LockKey::ScrollLock => usage::SCROLL_LOCK,
        }
    }
}

/// Returns true for the eight modifier usages, 0xE0 to 0xE7.
pub fn is_modifier(usage: u16) -> bool {
    (usage::LEFT_CTRL..=usage::RIGHT_GUI).contains(&usage)
}
