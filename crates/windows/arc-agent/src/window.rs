// SPDX-License-Identifier: MPL-2.0

//! The agent's hidden top-level window. Windows delivers clipboard updates,
//! delayed rendering requests, and display changes only to windows, so one
//! thread owns this window and the clipboard state.

use std::cell::RefCell;
use std::ffi::c_void;
use std::sync::Arc;
use std::sync::atomic::{AtomicIsize, Ordering};

use arc_proto::v1::agent_event::Body as Event;
use arc_proto::v1::{ClipboardFileList, ClipboardMessage, ClipboardSettings, TopologyApplied};
use crossbeam_channel::{Receiver, Sender};
use windows::Win32::Foundation::{HINSTANCE, HWND, LPARAM, LRESULT, WPARAM};
use windows::Win32::System::Com::{COINIT_APARTMENTTHREADED, CoInitializeEx};
use windows::Win32::System::DataExchange::AddClipboardFormatListener;
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, DefWindowProcW, DispatchMessageW, GetMessageW, MSG, PostMessageW, RegisterClassW,
    TranslateMessage, WINDOW_EX_STYLE, WM_APP, WM_CLIPBOARDUPDATE, WM_DESTROYCLIPBOARD, WM_DISPLAYCHANGE,
    WM_RENDERALLFORMATS, WM_RENDERFORMAT, WNDCLASSW, WS_OVERLAPPED,
};
use windows::core::{PCWSTR, w};

use crate::clipboard::Clipboard;
use crate::{Shared, apps, monitors};

/// Posted to the window when commands wait in its channel.
pub const WM_COMMANDS: u32 = WM_APP + 1;

pub enum WindowCommand {
    Settings(ClipboardSettings),
    Remote(ClipboardMessage),
    /// The list of files the host user copied, from the helper.
    FileList(ClipboardFileList),
    /// The input desktop changed. Clipboard sharing pauses on the secure desktop.
    Desktop {
        secure: bool,
    },
}

#[derive(Clone)]
pub struct WindowHandle {
    commands: Sender<WindowCommand>,
    hwnd: Arc<AtomicIsize>,
}

impl WindowHandle {
    pub fn send(&self, command: WindowCommand) {
        let _ = self.commands.send(command);
        let hwnd = HWND(self.hwnd.load(Ordering::Acquire) as *mut c_void);
        unsafe {
            let _ = PostMessageW(Some(hwnd), WM_COMMANDS, WPARAM(0), LPARAM(0));
        }
    }
}

struct WindowState {
    shared: Arc<Shared>,
    clipboard: Clipboard,
}

thread_local! {
    static STATE: RefCell<Option<WindowState>> = const { RefCell::new(None) };
}

/// Starts the window thread and waits until the window exists.
pub fn start(shared: Arc<Shared>) -> anyhow::Result<WindowHandle> {
    let (commands, receiver) = crossbeam_channel::unbounded();
    let hwnd = Arc::new(AtomicIsize::new(0));
    let (ready_tx, ready_rx) = crossbeam_channel::bounded(1);
    let slot = hwnd.clone();
    std::thread::Builder::new().name("window".into()).spawn(move || run(shared, receiver, slot, ready_tx))?;
    ready_rx.recv()??;
    Ok(WindowHandle { commands, hwnd })
}

fn run(
    shared: Arc<Shared>,
    commands: Receiver<WindowCommand>,
    slot: Arc<AtomicIsize>,
    ready: Sender<windows::core::Result<()>>,
) {
    // WIC converts clipboard images on this thread.
    if let Err(error) = unsafe { CoInitializeEx(None, COINIT_APARTMENTTHREADED) }.ok() {
        let _ = ready.send(Err(error));
        return;
    }
    let hwnd = match create_window() {
        Ok(hwnd) => hwnd,
        Err(error) => {
            let _ = ready.send(Err(error));
            return;
        }
    };
    slot.store(hwnd.0 as isize, Ordering::Release);
    let clipboard = Clipboard::new(shared.clone(), hwnd, commands);
    STATE.with(|state| *state.borrow_mut() = Some(WindowState { shared, clipboard }));
    if let Err(error) = unsafe { AddClipboardFormatListener(hwnd) } {
        tracing::warn!(%error, "clipboard listener not registered");
    }
    let _ = ready.send(Ok(()));

    let mut message = MSG::default();
    while unsafe { GetMessageW(&mut message, None, 0, 0) }.0 > 0 {
        unsafe {
            let _ = TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
}

fn create_window() -> windows::core::Result<HWND> {
    let module = unsafe { GetModuleHandleW(PCWSTR::null())? };
    let instance = HINSTANCE(module.0);
    let class_name = w!("DesktopArcAgentWindow");
    let class = WNDCLASSW {
        lpfnWndProc: Some(window_proc),
        hInstance: instance,
        lpszClassName: class_name,
        ..Default::default()
    };
    if unsafe { RegisterClassW(&class) } == 0 {
        return Err(windows::core::Error::from_win32());
    }
    // A hidden top-level window, because message-only windows miss the
    // WM_DISPLAYCHANGE broadcast.
    unsafe {
        CreateWindowExW(
            WINDOW_EX_STYLE(0),
            class_name,
            w!("DesktopArc Agent"),
            WS_OVERLAPPED,
            0,
            0,
            0,
            0,
            None,
            None,
            Some(instance),
            None,
        )
    }
}

unsafe extern "system" fn window_proc(hwnd: HWND, message: u32, wparam: WPARAM, lparam: LPARAM) -> LRESULT {
    // Clipboard calls on this thread can send messages back to this window,
    // such as WM_DESTROYCLIPBOARD from EmptyClipboard. Those find the state
    // borrowed and take the default handling.
    let handled = STATE.with(|state| {
        let Ok(mut state) = state.try_borrow_mut() else {
            return false;
        };
        let Some(state) = state.as_mut() else {
            return false;
        };
        state.handle(message, wparam)
    });
    if handled { LRESULT(0) } else { unsafe { DefWindowProcW(hwnd, message, wparam, lparam) } }
}

impl WindowState {
    fn handle(&mut self, message: u32, wparam: WPARAM) -> bool {
        match message {
            WM_COMMANDS => self.clipboard.drain_commands(),
            WM_CLIPBOARDUPDATE => self.clipboard.local_changed(),
            WM_RENDERFORMAT => self.clipboard.render(wparam.0 as u32),
            WM_RENDERALLFORMATS => self.clipboard.render_all(),
            WM_DESTROYCLIPBOARD => self.clipboard.replaced(),
            WM_DISPLAYCHANGE => self.report_monitors(),
            _ => return false,
        }
        true
    }

    /// Monitors changed outside a session request, for example after a
    /// monitor was unplugged, Win+P switched the projection mode, or an app
    /// such as a game set a monitor's mode.
    fn report_monitors(&self) {
        match monitors::current(&self.shared) {
            Ok(list) => self.shared.events.send(Event::MonitorsChanged(TopologyApplied {
                monitors: monitors::to_host(&list),
                targets: Vec::new(),
                full_screen_app: apps::full_screen_app(),
            })),
            Err(error) => tracing::warn!(%error, "monitor list failed after a display change"),
        }
    }
}
