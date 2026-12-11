// SPDX-License-Identifier: MPL-2.0

//! Entries of the Send keys menu per host platform, design document 11.
//!
//! Each entry sends fixed HID usages, pressed in order and released in
//! reverse, through [`Keyboard::combination`](crate::profile::Keyboard::combination),
//! which bypasses the keyboard profile.

use crate::profile::Platform;
use crate::usage::*;

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum SendKeysAction {
    /// Keys pressed in order and released in reverse.
    Keys(Vec<u16>),
    /// Ctrl+Alt+Del as a secure attention request.
    SecureAttention,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SendKeysEntry {
    pub title: String,
    pub action: SendKeysAction,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SendKeysGroup {
    pub title: String,
    pub entries: Vec<SendKeysEntry>,
}

fn keys(title: &str, usages: &[u16]) -> SendKeysEntry {
    SendKeysEntry { title: title.into(), action: SendKeysAction::Keys(usages.to_vec()) }
}

fn group(title: &str, entries: Vec<SendKeysEntry>) -> SendKeysGroup {
    SendKeysGroup { title: title.into(), entries }
}

/// Usage of the function key F1 to F24.
fn function_key(number: u16) -> u16 {
    match number {
        1..=12 => F1 + number - 1,
        _ => F13 + number - 13,
    }
}

fn function_keys(last: u16) -> impl Iterator<Item = SendKeysEntry> {
    (1..=last).map(|number| keys(&format!("F{number}"), &[function_key(number)]))
}

/// The menu for a host, in the order the client shows it.
pub fn menu(host: Platform) -> Vec<SendKeysGroup> {
    match host {
        Platform::Windows => vec![
            group(
                "System",
                vec![
                    SendKeysEntry { title: "Ctrl+Alt+Del".into(), action: SendKeysAction::SecureAttention },
                    keys("Ctrl+Shift+Esc", &[LEFT_CTRL, LEFT_SHIFT, ESCAPE]),
                    keys("Lock (Win+L)", &[LEFT_GUI, L]),
                ],
            ),
            group(
                "Apps and windows",
                vec![
                    keys("Alt+Tab", &[LEFT_ALT, TAB]),
                    keys("Alt+F4", &[LEFT_ALT, F4]),
                    keys("Win", &[LEFT_GUI]),
                    keys("Win+R", &[LEFT_GUI, R]),
                    keys("Win+D", &[LEFT_GUI, D]),
                    keys("Win+E", &[LEFT_GUI, E]),
                    keys("Win+Tab", &[LEFT_GUI, TAB]),
                ],
            ),
            group(
                "Screenshots",
                vec![
                    keys("Print Screen", &[PRINT_SCREEN]),
                    keys("Alt+Print Screen", &[LEFT_ALT, PRINT_SCREEN]),
                    keys("Win+Shift+S", &[LEFT_GUI, LEFT_SHIFT, S]),
                ],
            ),
            group(
                "Keys",
                function_keys(24)
                    .chain([
                        keys("Insert", &[INSERT]),
                        keys("Pause", &[PAUSE]),
                        keys("Scroll Lock", &[SCROLL_LOCK]),
                        keys("Num Lock", &[NUM_LOCK]),
                        keys("Caps Lock", &[CAPS_LOCK]),
                        keys("Menu", &[APPLICATION]),
                    ])
                    .collect(),
            ),
        ],
        Platform::Mac => vec![
            group(
                "System",
                vec![
                    keys("Force Quit (Cmd+Option+Esc)", &[LEFT_GUI, LEFT_ALT, ESCAPE]),
                    keys("Lock Screen (Ctrl+Cmd+Q)", &[LEFT_CTRL, LEFT_GUI, Q]),
                    keys("Spotlight (Cmd+Space)", &[LEFT_GUI, SPACE]),
                ],
            ),
            group(
                "Apps and windows",
                vec![
                    keys("Cmd+Tab", &[LEFT_GUI, TAB]),
                    keys("Cmd+Q", &[LEFT_GUI, Q]),
                    keys("Cmd+W", &[LEFT_GUI, W]),
                    keys("Mission Control (Ctrl+Up)", &[LEFT_CTRL, UP_ARROW]),
                ],
            ),
            group(
                "Screenshots",
                vec![
                    keys("Cmd+Shift+3", &[LEFT_GUI, LEFT_SHIFT, DIGIT_3]),
                    keys("Cmd+Shift+4", &[LEFT_GUI, LEFT_SHIFT, DIGIT_4]),
                    keys("Cmd+Shift+5", &[LEFT_GUI, LEFT_SHIFT, DIGIT_5]),
                ],
            ),
            group("Keys", function_keys(20).chain([keys("Caps Lock", &[CAPS_LOCK])]).collect()),
        ],
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn function_keys_cover_both_usage_ranges() {
        assert_eq!(function_key(1), F1);
        assert_eq!(function_key(12), F12);
        assert_eq!(function_key(13), F13);
        assert_eq!(function_key(24), F24);
    }

    #[test]
    fn windows_menu_starts_with_secure_attention() {
        let menu = menu(Platform::Windows);
        assert_eq!(menu.len(), 4);
        assert_eq!(menu[0].entries[0].action, SendKeysAction::SecureAttention);
        assert_eq!(menu[3].entries.len(), 30);
    }
}
