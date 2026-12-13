// SPDX-License-Identifier: MPL-2.0

//! Capture hints for automatic game mode, lock key reports, desktop
//! changes, design document 11, and local input for the host's refusal of
//! new sessions while someone uses the computer, design document 06.

use std::sync::Arc;
use std::sync::atomic::Ordering;
use std::time::Duration;

use arc_capture_dxgi::desktop::{self, DesktopInfo};
use arc_proto::v1::agent_event::Body as Event;
use arc_proto::v1::{CaptureHint, DesktopChanged, LockKeys};
use windows::Win32::Foundation::RECT;
use windows::Win32::UI::Input::KeyboardAndMouse::{GetAsyncKeyState, VIRTUAL_KEY, VK_LBUTTON, VK_MBUTTON, VK_RBUTTON};
use windows::Win32::UI::WindowsAndMessaging::{
    CURSOR_SHOWING, CURSOR_SUPPRESSED, CURSORINFO, GetClipCursor, GetCursorInfo, GetSystemMetrics, SM_CXVIRTUALSCREEN,
    SM_CYVIRTUALSCREEN, SM_XVIRTUALSCREEN, SM_YVIRTUALSCREEN,
};

use crate::Shared;
use crate::window::{WindowCommand, WindowHandle};

const POLL_INTERVAL: Duration = Duration::from_millis(50);

/// Local input reports go out at most this often.
const LOCAL_INPUT_REPORT_MS: i32 = 1_000;

/// A cursor that disappears within this time after pointer input from the
/// client was hidden by a game, which hides it on a click or on focus.
const GAME_HIDE_WINDOW_US: u64 = 1_000_000;

/// Capture ends once the cursor has been shown and free this long, so a
/// cursor that hides again right away continues the capture.
const CAPTURE_RELEASE_US: u64 = 200_000;

/// A confine starts capture once it has held this long with no mouse button
/// down. Windows clips the cursor while a window moves or resizes, and apps
/// clip it for the length of a drag, which needs no capture.
const CONFINE_SETTLE_US: u64 = 150_000;

pub fn start(shared: Arc<Shared>, window: WindowHandle) -> std::io::Result<()> {
    std::thread::Builder::new().name("hints".into()).spawn(move || run(shared, window))?;
    Ok(())
}

struct CursorState {
    hidden: bool,
    suppressed: bool,
}

fn run(shared: Arc<Shared>, window: WindowHandle) {
    let mut last_hint: Option<CaptureHint> = None;
    let mut last_locks: Option<LockKeys> = None;
    let mut last_desktop: Option<DesktopInfo> = None;
    let mut was_hidden = false;
    let mut hidden_by_input = false;
    let mut capturing = false;
    let mut free_since_us: Option<u64> = None;
    let mut settling_since_us: Option<u64> = None;
    let mut reported_local_tick: Option<u32> = None;
    loop {
        if let Ok(info) = desktop::input_desktop() {
            if last_desktop.as_ref() != Some(&info) {
                tracing::info!(desktop = %info.name, secure = info.secure, "input desktop changed");
                shared.events.send(Event::DesktopChanged(DesktopChanged {
                    desktop_name: info.name.clone(),
                    secure: info.secure,
                }));
                window.send(WindowCommand::Desktop { secure: info.secure });
                last_desktop = Some(info);
            }
        }

        if let Some(cursor) = cursor_state() {
            shared.cursor_suppressed.store(cursor.suppressed, Ordering::Relaxed);
            let now_us = arc_ipc_win::clock::now_micros();
            if cursor.hidden && !was_hidden {
                hidden_by_input = capturing || hidden_by_game(&shared, now_us);
            }
            if !cursor.hidden {
                hidden_by_input = false;
            }
            was_hidden = cursor.hidden;
            let confined = cursor_confined();
            if confined && !mouse_button_down() {
                settling_since_us.get_or_insert(now_us);
            } else {
                settling_since_us = None;
            }
            let confine_settled =
                settling_since_us.is_some_and(|since| now_us.saturating_sub(since) >= CONFINE_SETTLE_US);
            if (confined && (capturing || confine_settled)) || hidden_by_input {
                capturing = true;
                free_since_us = None;
            } else if capturing {
                let free_since = *free_since_us.get_or_insert(now_us);
                if now_us.saturating_sub(free_since) >= CAPTURE_RELEASE_US {
                    capturing = false;
                    free_since_us = None;
                }
            }
            let hint = CaptureHint {
                capture: capturing,
                cursor_confined: confined,
                cursor_hidden: cursor.hidden,
                fullscreen_window: false,
            };
            if last_hint.as_ref() != Some(&hint) {
                shared.events.send(Event::CaptureHint(hint));
                last_hint = Some(hint);
            }
        }

        let locks = arc_input_win::lock_keys();
        if last_locks.as_ref() != Some(&locks) {
            shared.events.send(Event::LockKeys(locks));
            last_locks = Some(locks);
        }

        if let Some(local) = arc_input_win::last_local_input() {
            // Signed, so input hidden behind an injection never reports an older time again.
            let newer =
                reported_local_tick.is_none_or(|tick| local.tick.wrapping_sub(tick) as i32 >= LOCAL_INPUT_REPORT_MS);
            if newer {
                shared.events.send(Event::LocalInputAgeMs(local.age_ms));
                reported_local_tick = Some(local.tick);
            }
        }
        std::thread::sleep(POLL_INTERVAL);
    }
}

/// Games hide the cursor on a click or on focus, so shortly after pointer
/// input from the client. Apps that hide the cursor while someone types hide
/// it after key input, which does not count.
fn hidden_by_game(shared: &Shared, now_us: u64) -> bool {
    let pointer_us = shared.last_pointer_input_us.load(Ordering::Relaxed);
    let key_us = shared.last_key_input_us.load(Ordering::Relaxed);
    now_us.saturating_sub(pointer_us) <= GAME_HIDE_WINDOW_US && key_us < pointer_us
}

/// Hidden means Windows draws no cursor for a reason other than touch or pen input.
fn cursor_state() -> Option<CursorState> {
    let mut info = CURSORINFO { cbSize: std::mem::size_of::<CURSORINFO>() as u32, ..Default::default() };
    unsafe { GetCursorInfo(&mut info) }.ok()?;
    let suppressed = info.flags.0 & CURSOR_SUPPRESSED.0 != 0;
    let showing = info.flags.0 & CURSOR_SHOWING.0 != 0;
    Some(CursorState { hidden: !showing && !suppressed, suppressed })
}

/// A clip rectangle smaller than the virtual desktop confines the cursor.
fn cursor_confined() -> bool {
    let mut clip = RECT::default();
    if unsafe { GetClipCursor(&mut clip) }.is_err() {
        return false;
    }
    let (left, top, width, height) = unsafe {
        (
            GetSystemMetrics(SM_XVIRTUALSCREEN),
            GetSystemMetrics(SM_YVIRTUALSCREEN),
            GetSystemMetrics(SM_CXVIRTUALSCREEN),
            GetSystemMetrics(SM_CYVIRTUALSCREEN),
        )
    };
    clip.left > left || clip.top > top || clip.right < left + width || clip.bottom < top + height
}

fn mouse_button_down() -> bool {
    let down = |key: VIRTUAL_KEY| unsafe { GetAsyncKeyState(key.0.into()) } < 0;
    down(VK_LBUTTON) || down(VK_RBUTTON) || down(VK_MBUTTON)
}
