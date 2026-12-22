// SPDX-License-Identifier: MPL-2.0

//! Input injection thread, attached to the input desktop.

use std::sync::Arc;
use std::sync::atomic::Ordering;
use std::time::Duration;

use arc_capture_dxgi::desktop;
use arc_input_win::{Injector, InputError};
use arc_proto::input::{InputKind, InputRecord};
use crossbeam_channel::{Receiver, RecvTimeoutError, Sender};
use windows::Win32::Foundation::{HWND, POINT, RECT};
use windows::Win32::System::Threading::THREAD_PRIORITY_HIGHEST;
use windows::Win32::UI::WindowsAndMessaging::{GetCursorPos, GetForegroundWindow, IsHungAppWindow, WindowFromPoint};

use crate::{Shared, apps, priority};

/// How long the agent waits for held input to be released before it exits.
const RELEASE_TIMEOUT: Duration = Duration::from_millis(500);

pub enum InputCommand {
    /// One or more 20-byte input records from the input, pointer, or pen channel.
    Records(Vec<u8>),
    /// Caps Lock state of the client's focused session window.
    CapsLock(bool),
    /// Releases held keys and buttons, and reports back when done.
    ReleaseAll(Option<Sender<()>>),
    /// Releases held input and forgets the session's pointer state.
    Reset,
    /// Desktop rectangles of the streamed displays.
    Displays(Vec<(u8, RECT)>),
}

pub fn start(shared: Arc<Shared>) -> std::io::Result<Sender<InputCommand>> {
    let (commands, receiver) = crossbeam_channel::unbounded();
    std::thread::Builder::new().name("input".into()).spawn(move || run(shared, receiver))?;
    Ok(commands)
}

/// Releases held input and waits briefly, so no key stays down after the agent exits.
pub fn release_and_wait(input: &Sender<InputCommand>) {
    let (done, finished) = crossbeam_channel::bounded(1);
    if input.send(InputCommand::ReleaseAll(Some(done))).is_ok() {
        let _ = finished.recv_timeout(RELEASE_TIMEOUT);
    }
}

fn run(shared: Arc<Shared>, commands: Receiver<InputCommand>) {
    priority::raise_thread(THREAD_PRIORITY_HIGHEST);
    if let Err(error) = desktop::attach_to_input_desktop() {
        tracing::warn!(%error, "input thread could not attach to the input desktop");
    }
    let mut injector = Injector::new();
    let mut unresponsive = UnresponsiveApp::default();
    loop {
        // Fingers that stay still go in again while no frame arrives.
        let received = match injector.touch_repeat_due() {
            Some(due) => commands.recv_deadline(due),
            None => commands.recv().map_err(RecvTimeoutError::from),
        };
        let command = match received {
            Ok(command) => command,
            Err(RecvTimeoutError::Timeout) => {
                with_retry(&mut injector, Injector::repeat_touch);
                continue;
            }
            Err(RecvTimeoutError::Disconnected) => break,
        };
        match command {
            InputCommand::Records(bytes) => {
                let records = match InputRecord::decode_all(&bytes) {
                    Ok(records) => records,
                    Err(error) => {
                        tracing::warn!(%error, "input message dropped");
                        continue;
                    }
                };
                for record in &records {
                    with_retry(&mut injector, |injector| injector.apply(record));
                    if let Some(window) = target_window(record.kind) {
                        unresponsive.check(window);
                    }
                    if is_pointer_input(record.kind) {
                        shared.last_pointer_input_us.store(arc_ipc_win::clock::now_micros(), Ordering::Relaxed);
                    } else if is_key_input(record.kind) {
                        shared.last_key_input_us.store(arc_ipc_win::clock::now_micros(), Ordering::Relaxed);
                    }
                }
                shared.last_pointer_sequence.store(injector.last_pointer_sequence(), Ordering::Relaxed);
            }
            InputCommand::CapsLock(caps_lock) => {
                with_retry(&mut injector, |injector| injector.sync_caps_lock(caps_lock))
            }
            InputCommand::ReleaseAll(done) => {
                with_retry(&mut injector, Injector::release_all);
                if let Some(done) = done {
                    let _ = done.send(());
                }
            }
            InputCommand::Reset => with_retry(&mut injector, Injector::reset),
            InputCommand::Displays(rects) => injector.set_displays(rects),
        }
    }
}

/// The app the client's input goes to while that app does not respond.
/// Windows accepts input for such an app without an error, and the keys and
/// clicks then look ignored to the user. The log names the app once when
/// that starts and once when the input reaches a responding app again.
#[derive(Default)]
struct UnresponsiveApp {
    process_id: Option<u32>,
}

impl UnresponsiveApp {
    fn check(&mut self, window: HWND) {
        let window = app_window(window);
        let process_id = unsafe { IsHungAppWindow(window) }.as_bool().then(|| apps::window_process(window));
        if process_id == self.process_id {
            return;
        }
        self.process_id = process_id;
        match process_id {
            Some(process_id) => {
                tracing::warn!(app = apps::executable_name(process_id), "input goes to an app that does not respond")
            }
            None => tracing::info!("input goes to a responding app again"),
        }
    }
}

#[link(name = "user32", kind = "raw-dylib")]
unsafe extern "system" {
    /// The window that a "Not Responding" stand-in covers, or null for any
    /// other window. user32.dll exports it without documentation, and the
    /// SDK's import library leaves it out.
    fn HungWindowFromGhostWindow(ghost: HWND) -> HWND;
}

/// The app's own window for a window that received input. About five
/// seconds after a window stops responding, Windows covers it with a stand-in
/// of class "Ghost" that belongs to dwm.exe and takes the foreground and the
/// clicks, so the app's name comes from the window it covers.
fn app_window(window: HWND) -> HWND {
    let hung = unsafe { HungWindowFromGhostWindow(window) };
    if hung.is_invalid() { window } else { hung }
}

/// The window that received a key press or a click. A click moves the
/// pointer first, so this holds once the record went in. Other input is too
/// frequent to look up its window each time.
fn target_window(kind: InputKind) -> Option<HWND> {
    match kind {
        InputKind::KeyDown => Some(unsafe { GetForegroundWindow() }),
        InputKind::ButtonDown => {
            let mut position = POINT::default();
            unsafe { GetCursorPos(&mut position) }.ok()?;
            Some(unsafe { WindowFromPoint(position) })
        }
        _ => None,
    }
}

fn is_pointer_input(kind: InputKind) -> bool {
    matches!(
        kind,
        InputKind::PointerMove
            | InputKind::RelativeMove
            | InputKind::ButtonDown
            | InputKind::ButtonUp
            | InputKind::Wheel
    )
}

fn is_key_input(kind: InputKind) -> bool {
    matches!(kind, InputKind::KeyDown | InputKind::KeyUp | InputKind::Text)
}

/// Windows refuses injection into a desktop the thread is not attached to,
/// for keys and the mouse as well as for pen and touch. After a desktop switch the
/// thread follows the input desktop and tries once more.
fn with_retry(injector: &mut Injector, mut apply: impl FnMut(&mut Injector) -> Result<(), InputError>) {
    let error = match apply(injector) {
        Ok(()) => return,
        Err(error) => error,
    };
    if !matches!(error, InputError::Blocked { .. } | InputError::PointerRefused(_)) {
        tracing::warn!(%error, "input injection failed");
        return;
    }
    match desktop::attach_to_input_desktop() {
        Ok(info) => {
            tracing::info!(desktop = %info.name, "input re-attached");
            if let Err(error) = apply(injector) {
                tracing::warn!(%error, "input injection failed after re-attaching");
            }
        }
        Err(error) => tracing::warn!(%error, "re-attaching input to the input desktop failed"),
    }
}
