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
            if cursor.hidden && !was_hidden {
                let since_input = arc_ipc_win::clock::now_micros()
                    .saturating_sub(shared.last_pointer_input_us.load(Ordering::Relaxed));
                hidden_by_input = since_input <= GAME_HIDE_WINDOW_US;
            }
            if !cursor.hidden {
                hidden_by_input = false;
            }
            was_hidden = cursor.hidden;
            let confined = cursor_confined();
            let hint = CaptureHint {
                capture: confined || hidden_by_input,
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
