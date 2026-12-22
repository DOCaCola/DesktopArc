// SPDX-License-Identifier: MPL-2.0

//! Keyboard profiles, which the clients apply before they encode key
//! records, design documents 05 and 11.
//!
//! A profile remaps keys, places Alt and the Windows key where the chosen
//! layout has them, and converts shortcuts between platforms, in that order.
//! [`Keyboard`] remembers which host keys each held physical key sent, so
//! the release reaches the host as the same keys even after the profile
//! changed.
//!
//! Shortcut conversions cover a Mac client on a Windows host. A Command key
//! goes out only once the next key shows what it is for. A key from the
//! conversion table turns it into Ctrl or into the table's combination, any
//! other key sends it as the Windows key, and a Command key released on its
//! own taps the Windows key.
//!
//! With delayed modifiers, Alt and the Windows key wait in the same way for
//! the next key or click, and go out as a tap when released on their own.
//! A Mac shortcut that macOS handles itself, such as Command+Tab, then
//! leaves no key on the host that opens the Start menu or a menu bar.

use crate::{is_modifier, usage};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Platform {
    Mac,
    Windows,
}

/// Which arrangement of the keys beside the space bar the host sees.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum KeyLayout {
    /// Control, Option, Command from the outside in.
    Mac,
    /// Ctrl, Win, Alt from the outside in.
    Windows,
}

impl KeyLayout {
    pub fn of(platform: Platform) -> KeyLayout {
        match platform {
            Platform::Mac => KeyLayout::Mac,
            Platform::Windows => KeyLayout::Windows,
        }
    }
}

/// Sends a physical key as another key or as a combination, pressed in order.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct KeyRemap {
    pub from: u16,
    pub to: Vec<u16>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct KeyboardProfile {
    pub remaps: Vec<KeyRemap>,
    pub layout: KeyLayout,
    /// Applies while the layout is the client's own, design document 11.
    pub shortcut_conversions: bool,
    /// Alt and the Windows key reach the host only with the next key or
    /// click, or as a tap when released on their own.
    pub delays_modifiers: bool,
}

impl KeyboardProfile {
    /// The client's own layout, with shortcut conversions when the host runs
    /// another platform, and delayed modifiers on Macs, whose own shortcuts
    /// start with Option and Command.
    pub fn default_for(client: Platform, host: Platform) -> KeyboardProfile {
        KeyboardProfile {
            remaps: Vec::new(),
            layout: KeyLayout::of(client),
            shortcut_conversions: client != host,
            delays_modifiers: client == Platform::Mac,
        }
    }
}

/// What the client sends for a key event.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum KeyAction {
    Down(u16),
    Up(u16),
    /// Ctrl+Alt+Del as a secure attention request.
    SecureAttention,
}

/// Command plus one of these keys reaches a Windows host as Ctrl plus the same key.
const CTRL_SHORTCUTS: [u16; 9] =
    [usage::C, usage::X, usage::V, usage::A, usage::Z, usage::S, usage::P, usage::F, usage::T];

/// A physical key the client holds down.
struct HeldKey {
    physical: u16,
    /// Host keys it went down as, in press order.
    sent: Vec<u16>,
    /// Modifiers it released on the host, which go down again with its release while still held.
    lifted: Vec<u16>,
}

/// The keyboard of one session.
pub struct Keyboard {
    client: Platform,
    host: Platform,
    profile: KeyboardProfile,
    held: Vec<HeldKey>,
    /// Command keys whose Windows key the host has not received yet.
    pending_command: Vec<u16>,
    /// Delayed Alt and Windows keys that the host has not received yet.
    pending_modifiers: Vec<u16>,
    /// The host holds Ctrl in place of Command for a converted shortcut.
    command_as_ctrl: bool,
    /// A shortcut used the pending Command keys, so releasing them taps nothing.
    command_used: bool,
}

impl Keyboard {
    pub fn new(client: Platform, host: Platform) -> Keyboard {
        Keyboard {
            client,
            host,
            profile: KeyboardProfile::default_for(client, host),
            held: Vec::new(),
            pending_command: Vec::new(),
            pending_modifiers: Vec::new(),
            command_as_ctrl: false,
            command_used: false,
        }
    }

    /// Keys already held keep the host keys they went down as.
    pub fn set_profile(&mut self, profile: KeyboardProfile) {
        self.profile = profile;
    }

    /// The host released everything, so nothing is held any more.
    pub fn release_all(&mut self) {
        self.held.clear();
        self.pending_command.clear();
        self.pending_modifiers.clear();
        self.command_as_ctrl = false;
        self.command_used = false;
    }

    pub fn key(&mut self, physical: u16, down: bool) -> Vec<KeyAction> {
        if down { self.press(physical) } else { self.release(physical) }
    }

    /// A mouse button goes down. Command+click becomes Ctrl+click, which
    /// extends a selection on Windows as Command+click does on a Mac.
    pub fn button_down(&mut self) -> Vec<KeyAction> {
        let mut actions = self.send_pending_modifiers();
        if !self.pending_command.is_empty() && !self.command_as_ctrl {
            self.command_used = true;
            self.command_as_ctrl = true;
            actions.push(KeyAction::Down(usage::LEFT_CTRL));
        }
        actions
    }

    /// Presses `keys` in order and releases them in reverse, past remaps, the
    /// layout, and shortcut conversions, design document 11. Modifiers the
    /// host holds for keys the user keeps down come up for the combination
    /// and go down again after it, unless the combination uses them, which
    /// leaves them down.
    pub fn combination(&self, keys: &[u16]) -> Vec<KeyAction> {
        let held: Vec<u16> = self.host_held().filter(|&key| is_modifier(key)).collect();
        let lifted: Vec<u16> = held.iter().copied().filter(|key| !keys.contains(key)).collect();
        let pressed: Vec<u16> = keys.iter().copied().filter(|key| !held.contains(key)).collect();
        let mut actions: Vec<KeyAction> = lifted.iter().map(|&key| KeyAction::Up(key)).collect();
        actions.extend(pressed.iter().map(|&key| KeyAction::Down(key)));
        actions.extend(pressed.iter().rev().map(|&key| KeyAction::Up(key)));
        actions.extend(lifted.iter().map(|&key| KeyAction::Down(key)));
        actions
    }

    fn converts(&self) -> bool {
        self.profile.shortcut_conversions
            && self.profile.layout == KeyLayout::of(self.client)
            && self.client == Platform::Mac
            && self.host == Platform::Windows
    }

    /// Windows ignores an injected Ctrl+Alt+Del, so the combination travels as
    /// a request with either layout, using the keys that are Ctrl and Alt there.
    fn asks_for_secure_attention(&self, key: u16) -> bool {
        self.client == Platform::Mac
            && self.host == Platform::Windows
            && matches!(key, usage::BACKSPACE | usage::DELETE)
            && self.host_holds(is_ctrl)
            && self.host_holds(is_alt)
    }

    fn press(&mut self, physical: u16) -> Vec<KeyAction> {
        // Key repeat sends the last key of the held combination again.
        if let Some(held) = self.held.iter().find(|held| held.physical == physical) {
            return held.sent.last().map(|&key| vec![KeyAction::Down(key)]).unwrap_or_default();
        }
        let targets = match self.profile.remaps.iter().find(|remap| remap.from == physical) {
            Some(remap) => remap.to.clone(),
            None => vec![physical],
        };
        let mut actions = Vec::new();
        let mut held = HeldKey { physical, sent: Vec::new(), lifted: Vec::new() };
        for target in targets {
            let key = self.with_layout(target);
            self.press_key(key, &mut held, &mut actions);
        }
        self.held.push(held);
        actions
    }

    fn press_key(&mut self, key: u16, held: &mut HeldKey, actions: &mut Vec<KeyAction>) {
        let converts_command = self.converts() && is_command(key);
        if self.profile.delays_modifiers && (is_alt(key) || is_command(key)) && !converts_command {
            self.pending_modifiers.push(key);
            held.sent.push(key);
            return;
        }
        actions.extend(self.send_pending_modifiers());
        if self.asks_for_secure_attention(key) {
            actions.push(KeyAction::SecureAttention);
            return;
        }
        if !self.converts() {
            actions.push(KeyAction::Down(key));
            held.sent.push(key);
            return;
        }
        if is_command(key) {
            self.pending_command.push(key);
            held.sent.push(key);
            return;
        }
        if is_modifier(key) || (self.pending_command.is_empty() && !self.command_as_ctrl) {
            actions.push(KeyAction::Down(key));
            held.sent.push(key);
            return;
        }
        let shift_held: Vec<u16> = self.host_held().filter(|&key| is_shift(key)).collect();
        match key {
            usage::Z if !shift_held.is_empty() => {
                // Shift+Command+Z is redo, which Windows apps put on Ctrl+Y.
                actions.extend(shift_held.iter().map(|&shift| KeyAction::Up(shift)));
                held.lifted = shift_held;
                self.hold_ctrl_for_command(actions);
                actions.push(KeyAction::Down(usage::Y));
                held.sent.push(usage::Y);
            }
            usage::Q => {
                // Command+Q quits, which Windows apps put on Alt+F4.
                self.drop_ctrl_for_command(actions);
                self.command_used = true;
                actions.extend([KeyAction::Down(usage::LEFT_ALT), KeyAction::Down(usage::F4)]);
                held.sent.extend([usage::LEFT_ALT, usage::F4]);
            }
            key if CTRL_SHORTCUTS.contains(&key) => {
                self.hold_ctrl_for_command(actions);
                actions.push(KeyAction::Down(key));
                held.sent.push(key);
            }
            key => {
                // No conversion, so the Command keys reach the host as Windows keys.
                self.drop_ctrl_for_command(actions);
                actions.extend(self.pending_command.drain(..).map(KeyAction::Down));
                actions.push(KeyAction::Down(key));
                held.sent.push(key);
            }
        }
    }

    fn release(&mut self, physical: u16) -> Vec<KeyAction> {
        let Some(index) = self.held.iter().position(|held| held.physical == physical) else {
            return Vec::new();
        };
        let held = self.held.remove(index);
        let mut actions = Vec::new();
        for &key in held.sent.iter().rev() {
            if let Some(pending) = self.pending_command.iter().position(|&pending| pending == key) {
                self.pending_command.remove(pending);
                self.release_pending_command(key, &mut actions);
            } else if let Some(pending) = self.pending_modifiers.iter().position(|&pending| pending == key) {
                // Released on its own, the modifier taps.
                self.pending_modifiers.remove(pending);
                actions.extend([KeyAction::Down(key), KeyAction::Up(key)]);
            } else {
                actions.push(KeyAction::Up(key));
            }
        }
        let still_held: Vec<u16> =
            held.lifted.into_iter().filter(|&key| self.host_held().any(|held| held == key)).collect();
        actions.extend(still_held.into_iter().map(KeyAction::Down));
        actions
    }

    /// The delayed modifiers go down before the key or click that follows them.
    fn send_pending_modifiers(&mut self) -> Vec<KeyAction> {
        self.pending_modifiers.drain(..).map(KeyAction::Down).collect()
    }

    /// A Command key the host never received comes up. Released on its own
    /// it taps the Windows key, after a shortcut it releases the Ctrl that stood in for it.
    fn release_pending_command(&mut self, key: u16, actions: &mut Vec<KeyAction>) {
        if !self.command_used {
            actions.extend([KeyAction::Down(key), KeyAction::Up(key)]);
        }
        if self.pending_command.is_empty() {
            self.drop_ctrl_for_command(actions);
            self.command_used = false;
        }
    }

    fn hold_ctrl_for_command(&mut self, actions: &mut Vec<KeyAction>) {
        self.command_used = true;
        if !self.command_as_ctrl {
            self.command_as_ctrl = true;
            actions.push(KeyAction::Down(usage::LEFT_CTRL));
        }
    }

    fn drop_ctrl_for_command(&mut self, actions: &mut Vec<KeyAction>) {
        if self.command_as_ctrl {
            self.command_as_ctrl = false;
            actions.push(KeyAction::Up(usage::LEFT_CTRL));
        }
    }

    /// Keys the host holds down, without the pending Command keys and delayed modifiers.
    fn host_held(&self) -> impl Iterator<Item = u16> + '_ {
        self.held
            .iter()
            .flat_map(|held| held.sent.iter().copied())
            .filter(|key| !self.pending_command.contains(key) && !self.pending_modifiers.contains(key))
            .chain(self.command_as_ctrl.then_some(usage::LEFT_CTRL))
    }

    fn host_holds(&self, wanted: fn(u16) -> bool) -> bool {
        self.host_held().any(wanted)
    }

    /// Swaps Alt and the Windows key on both sides when the layout differs from the client's own.
    fn with_layout(&self, key: u16) -> u16 {
        if self.profile.layout == KeyLayout::of(self.client) {
            return key;
        }
        match key {
            usage::LEFT_ALT => usage::LEFT_GUI,
            usage::LEFT_GUI => usage::LEFT_ALT,
            usage::RIGHT_ALT => usage::RIGHT_GUI,
            usage::RIGHT_GUI => usage::RIGHT_ALT,
            key => key,
        }
    }
}

fn is_command(key: u16) -> bool {
    matches!(key, usage::LEFT_GUI | usage::RIGHT_GUI)
}

fn is_ctrl(key: u16) -> bool {
    matches!(key, usage::LEFT_CTRL | usage::RIGHT_CTRL)
}

fn is_alt(key: u16) -> bool {
    matches!(key, usage::LEFT_ALT | usage::RIGHT_ALT)
}

fn is_shift(key: u16) -> bool {
    matches!(key, usage::LEFT_SHIFT | usage::RIGHT_SHIFT)
}

#[cfg(test)]
mod tests {
    use super::KeyAction::{Down, SecureAttention, Up};
    use super::*;
    use crate::usage::*;

    fn mac_on_windows() -> Keyboard {
        Keyboard::new(Platform::Mac, Platform::Windows)
    }

    fn run(keyboard: &mut Keyboard, events: &[(u16, bool)]) -> Vec<KeyAction> {
        events.iter().flat_map(|&(key, down)| keyboard.key(key, down)).collect()
    }

    #[test]
    fn command_c_becomes_ctrl_c() {
        let mut keyboard = mac_on_windows();
        let actions =
            run(&mut keyboard, &[(LEFT_GUI, true), (C, true), (C, false), (V, true), (V, false), (LEFT_GUI, false)]);
        assert_eq!(actions, [Down(LEFT_CTRL), Down(C), Up(C), Down(V), Up(V), Up(LEFT_CTRL)]);
    }

    #[test]
    fn command_alone_taps_the_windows_key() {
        let mut keyboard = mac_on_windows();
        assert_eq!(run(&mut keyboard, &[(LEFT_GUI, true), (LEFT_GUI, false)]), [Down(LEFT_GUI), Up(LEFT_GUI)]);
    }

    #[test]
    fn other_keys_send_the_windows_key() {
        let mut keyboard = mac_on_windows();
        let actions = run(&mut keyboard, &[(LEFT_GUI, true), (L, true), (L, false), (LEFT_GUI, false)]);
        assert_eq!(actions, [Down(LEFT_GUI), Down(L), Up(L), Up(LEFT_GUI)]);
    }

    #[test]
    fn shift_command_z_becomes_ctrl_y() {
        let mut keyboard = mac_on_windows();
        let actions = run(
            &mut keyboard,
            &[(LEFT_SHIFT, true), (LEFT_GUI, true), (Z, true), (Z, false), (LEFT_GUI, false), (LEFT_SHIFT, false)],
        );
        assert_eq!(
            actions,
            [
                Down(LEFT_SHIFT),
                Up(LEFT_SHIFT),
                Down(LEFT_CTRL),
                Down(Y),
                Up(Y),
                Down(LEFT_SHIFT),
                Up(LEFT_CTRL),
                Up(LEFT_SHIFT)
            ]
        );
    }

    #[test]
    fn command_q_becomes_alt_f4() {
        let mut keyboard = mac_on_windows();
        let actions = run(&mut keyboard, &[(LEFT_GUI, true), (Q, true), (Q, false), (LEFT_GUI, false)]);
        assert_eq!(actions, [Down(LEFT_ALT), Down(F4), Up(F4), Up(LEFT_ALT)]);
    }

    #[test]
    fn ctrl_option_delete_asks_for_secure_attention() {
        let mut keyboard = mac_on_windows();
        let actions = run(&mut keyboard, &[(LEFT_CTRL, true), (LEFT_ALT, true), (BACKSPACE, true), (BACKSPACE, false)]);
        assert_eq!(actions, [Down(LEFT_CTRL), Down(LEFT_ALT), SecureAttention]);
    }

    #[test]
    fn the_windows_layout_asks_for_secure_attention_with_command_as_alt() {
        let windows_layout = || {
            let mut keyboard = mac_on_windows();
            keyboard.set_profile(KeyboardProfile {
                layout: KeyLayout::Windows,
                ..KeyboardProfile::default_for(Platform::Mac, Platform::Windows)
            });
            keyboard
        };
        for delete in [BACKSPACE, DELETE] {
            let events = [(LEFT_CTRL, true), (LEFT_GUI, true), (delete, true), (delete, false)];
            assert_eq!(run(&mut windows_layout(), &events), [Down(LEFT_CTRL), Down(LEFT_ALT), SecureAttention]);
        }

        // Option is the Windows key there.
        let events = [(LEFT_CTRL, true), (LEFT_ALT, true), (DELETE, true)];
        assert_eq!(run(&mut windows_layout(), &events), [Down(LEFT_CTRL), Down(LEFT_GUI), Down(DELETE)]);
    }

    #[test]
    fn command_click_becomes_ctrl_click() {
        let mut keyboard = mac_on_windows();
        let mut actions = keyboard.key(LEFT_GUI, true);
        actions.extend(keyboard.button_down());
        actions.extend(keyboard.key(LEFT_GUI, false));
        assert_eq!(actions, [Down(LEFT_CTRL), Up(LEFT_CTRL)]);
    }

    #[test]
    fn windows_layout_swaps_option_and_command_without_conversions() {
        let mut keyboard = mac_on_windows();
        keyboard.set_profile(KeyboardProfile {
            layout: KeyLayout::Windows,
            ..KeyboardProfile::default_for(Platform::Mac, Platform::Windows)
        });
        let actions = run(&mut keyboard, &[(LEFT_GUI, true), (C, true), (C, false), (LEFT_GUI, false)]);
        assert_eq!(actions, [Down(LEFT_ALT), Down(C), Up(C), Up(LEFT_ALT)]);
    }

    #[test]
    fn remapped_keys_release_what_they_pressed_after_a_profile_change() {
        let mut keyboard = mac_on_windows();
        keyboard.set_profile(KeyboardProfile {
            remaps: vec![KeyRemap { from: CAPS_LOCK, to: vec![LEFT_CTRL] }],
            ..KeyboardProfile::default_for(Platform::Mac, Platform::Windows)
        });
        let mut actions = keyboard.key(CAPS_LOCK, true);
        keyboard.set_profile(KeyboardProfile::default_for(Platform::Mac, Platform::Windows));
        actions.extend(keyboard.key(CAPS_LOCK, false));
        assert_eq!(actions, [Down(LEFT_CTRL), Up(LEFT_CTRL)]);
    }

    #[test]
    fn same_platform_sends_keys_unchanged() {
        let mut keyboard = Keyboard::new(Platform::Windows, Platform::Windows);
        let actions = run(&mut keyboard, &[(LEFT_GUI, true), (C, true), (C, false), (LEFT_GUI, false)]);
        assert_eq!(actions, [Down(LEFT_GUI), Down(C), Up(C), Up(LEFT_GUI)]);
    }

    #[test]
    fn combinations_bypass_conversions_and_keep_held_modifiers() {
        let mut keyboard = mac_on_windows();
        keyboard.key(LEFT_SHIFT, true);
        keyboard.key(LEFT_CTRL, true);
        assert_eq!(
            keyboard.combination(&[LEFT_GUI, LEFT_SHIFT, S]),
            [Up(LEFT_CTRL), Down(LEFT_GUI), Down(S), Up(S), Up(LEFT_GUI), Down(LEFT_CTRL)]
        );
    }

    #[test]
    fn combinations_leave_pending_command_keys_alone() {
        let mut keyboard = mac_on_windows();
        keyboard.key(LEFT_GUI, true);
        assert_eq!(keyboard.combination(&[LEFT_ALT, TAB]), [Down(LEFT_ALT), Down(TAB), Up(TAB), Up(LEFT_ALT)]);
        assert_eq!(keyboard.key(LEFT_GUI, false), [Down(LEFT_GUI), Up(LEFT_GUI)]);
    }

    #[test]
    fn option_waits_for_the_next_key() {
        let mut keyboard = mac_on_windows();
        let actions = run(&mut keyboard, &[(LEFT_ALT, true), (F, true), (F, false), (LEFT_ALT, false)]);
        assert_eq!(actions, [Down(LEFT_ALT), Down(F), Up(F), Up(LEFT_ALT)]);
        assert_eq!(keyboard.key(LEFT_ALT, true), []);
    }

    #[test]
    fn option_alone_taps_alt() {
        let mut keyboard = mac_on_windows();
        assert_eq!(run(&mut keyboard, &[(LEFT_ALT, true), (LEFT_ALT, false)]), [Down(LEFT_ALT), Up(LEFT_ALT)]);
    }

    #[test]
    fn option_click_sends_alt_before_the_click() {
        let mut keyboard = mac_on_windows();
        let mut actions = keyboard.key(LEFT_ALT, true);
        actions.extend(keyboard.button_down());
        actions.extend(keyboard.key(LEFT_ALT, false));
        assert_eq!(actions, [Down(LEFT_ALT), Up(LEFT_ALT)]);
    }

    #[test]
    fn a_shortcut_that_macos_handles_leaves_nothing_on_the_host() {
        let mut keyboard = mac_on_windows();
        keyboard.set_profile(KeyboardProfile {
            layout: KeyLayout::Windows,
            ..KeyboardProfile::default_for(Platform::Mac, Platform::Windows)
        });
        // Command goes down, macOS takes Tab for the app switcher, and the window loses focus.
        assert_eq!(keyboard.key(LEFT_GUI, true), []);
        keyboard.release_all();
        assert_eq!(keyboard.key(LEFT_GUI, false), []);
    }

    #[test]
    fn modifiers_go_out_at_once_without_the_delay() {
        let mut keyboard = mac_on_windows();
        keyboard.set_profile(KeyboardProfile {
            delays_modifiers: false,
            ..KeyboardProfile::default_for(Platform::Mac, Platform::Windows)
        });
        assert_eq!(keyboard.key(LEFT_ALT, true), [Down(LEFT_ALT)]);
        assert_eq!(keyboard.key(LEFT_ALT, false), [Up(LEFT_ALT)]);
    }
}
