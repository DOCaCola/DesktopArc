// SPDX-License-Identifier: MPL-2.0

//! The local restore shortcut, design document 03.
//!
//! A low-level keyboard hook sees every key press in the session. Key
//! presses the agent injected for the client carry `LLKHF_INJECTED` and do
//! not count, so only a person at the host can trigger the shortcut.

use std::sync::{Arc, Mutex, OnceLock};

use arc_proto::v1::agent_event::Body as Event;
use windows::Win32::Foundation::{HINSTANCE, LPARAM, LRESULT, WPARAM};
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::System::Threading::THREAD_PRIORITY_HIGHEST;
use windows::Win32::UI::WindowsAndMessaging::{
    CallNextHookEx, GetMessageW, HC_ACTION, KBDLLHOOKSTRUCT, LLKHF_INJECTED, MSG, SetWindowsHookExW, WH_KEYBOARD_LL,
    WM_KEYDOWN, WM_SYSKEYDOWN,
};
use windows::core::PCWSTR;

use crate::{Shared, priority};

const VK_SHIFT: u32 = 0x10;
const VK_CONTROL: u32 = 0x11;
const VK_MENU: u32 = 0x12;

struct HookState {
    shared: Arc<Shared>,
    /// Keys a person at the host holds down, with left and right modifiers merged.
    pressed: Mutex<Vec<u32>>,
}

static STATE: OnceLock<HookState> = OnceLock::new();

pub fn start(shared: Arc<Shared>) -> std::io::Result<()> {
    let _ = STATE.set(HookState { shared, pressed: Mutex::new(Vec::new()) });
    std::thread::Builder::new().name("keyboard-hook".into()).spawn(run)?;
    Ok(())
}

/// The hook runs on this thread's message loop. Every key the input thread
/// injects waits until this thread has seen it, so it runs at the input
/// thread's priority.
fn run() {
    priority::raise_thread(THREAD_PRIORITY_HIGHEST);
    let module = unsafe { GetModuleHandleW(PCWSTR::null()) }.ok().map(|module| HINSTANCE(module.0));
    if let Err(error) = unsafe { SetWindowsHookExW(WH_KEYBOARD_LL, Some(keyboard_proc), module, 0) } {
        tracing::warn!(%error, "keyboard hook not installed, the local restore shortcut is off");
        return;
    }
    let mut message = MSG::default();
    while unsafe { GetMessageW(&mut message, None, 0, 0) }.0 > 0 {}
}

unsafe extern "system" fn keyboard_proc(code: i32, wparam: WPARAM, lparam: LPARAM) -> LRESULT {
    if code == HC_ACTION as i32 {
        if let Some(state) = STATE.get() {
            let event = unsafe { &*(lparam.0 as *const KBDLLHOOKSTRUCT) };
            if event.flags.0 & LLKHF_INJECTED.0 == 0 {
                let down = matches!(wparam.0 as u32, WM_KEYDOWN | WM_SYSKEYDOWN);
                state.key(event.vkCode, down);
            }
        }
    }
    unsafe { CallNextHookEx(None, code, wparam, lparam) }
}

impl HookState {
    fn key(&self, virtual_key: u32, down: bool) {
        let key = merge_sides(virtual_key);
        let mut pressed = self.pressed.lock().expect("pressed keys lock");
        if !down {
            pressed.retain(|held| *held != key);
            return;
        }
        // Auto-repeat sends more key-down events for a held key, which must not trigger again.
        if pressed.contains(&key) {
            return;
        }
        pressed.push(key);
        let shortcut = self.shared.restore_shortcut.lock().expect("shortcut lock").clone();
        let complete =
            !shortcut.is_empty() && shortcut.contains(&key) && shortcut.iter().all(|wanted| pressed.contains(wanted));
        if complete {
            tracing::info!("local restore shortcut pressed");
            self.shared.events.send(Event::LocalRestoreRequested(true));
        }
    }
}

/// Shortcuts name Shift, Ctrl, and Alt without a side.
fn merge_sides(virtual_key: u32) -> u32 {
    match virtual_key {
        0xA0 | 0xA1 => VK_SHIFT,
        0xA2 | 0xA3 => VK_CONTROL,
        0xA4 | 0xA5 => VK_MENU,
        other => other,
    }
}
