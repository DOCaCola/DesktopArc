// SPDX-License-Identifier: MPL-2.0

//! Watches the clipboard for copied files, design document 16.
//!
//! File Explorer puts copied files on the clipboard through OLE. A process
//! of the signed-in user sees them as `CF_HDROP`, while the agent, which
//! runs as SYSTEM, sees only the OLE data object. So the helper reads the
//! paths and reports each copy once, with its clipboard sequence number.
//! Windows can send more than one update for a copy, as it does for the
//! OLE clipboard of PowerShell's `Set-Clipboard -Path`.

use std::cell::{Cell, OnceCell};
use std::time::Duration;

use arc_proto::v1::ClipboardFiles;
use crossbeam_channel::{Receiver, Sender};
use windows::Win32::Foundation::{HINSTANCE, HWND, LPARAM, LRESULT, WPARAM};
use windows::Win32::System::DataExchange::{
    AddClipboardFormatListener, CloseClipboard, GetClipboardData, GetClipboardSequenceNumber,
    IsClipboardFormatAvailable, OpenClipboard,
};
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::UI::Shell::{DragQueryFileW, HDROP};
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, DefWindowProcW, DispatchMessageW, GetMessageW, HWND_MESSAGE, MSG, RegisterClassW, WINDOW_EX_STYLE,
    WINDOW_STYLE, WM_CLIPBOARDUPDATE, WNDCLASSW,
};
use windows::core::{PCWSTR, w};

const CF_HDROP: u32 = 15;
const OPEN_ATTEMPTS: u32 = 10;
const OPEN_RETRY_DELAY: Duration = Duration::from_millis(10);

thread_local! {
    /// Where the window procedure reports copies.
    static COPIES: OnceCell<Sender<ClipboardFiles>> = const { OnceCell::new() };
    /// The sequence number of the last reported copy.
    static LAST_COPY: Cell<u64> = const { Cell::new(0) };
}

/// Starts watching on a thread with a message-only window, and returns the
/// copies of files as they happen.
pub fn watch() -> anyhow::Result<Receiver<ClipboardFiles>> {
    let (sender, receiver) = crossbeam_channel::unbounded();
    let (ready_sender, ready) = crossbeam_channel::bounded(1);
    std::thread::Builder::new().name("clipboard".into()).spawn(move || run(sender, ready_sender))?;
    ready.recv()??;
    Ok(receiver)
}

fn run(copies: Sender<ClipboardFiles>, ready: Sender<windows::core::Result<()>>) {
    COPIES.with(|cell| {
        let _ = cell.set(copies);
    });
    let hwnd = match create_window() {
        Ok(hwnd) => hwnd,
        Err(error) => {
            let _ = ready.send(Err(error));
            return;
        }
    };
    if let Err(error) = unsafe { AddClipboardFormatListener(hwnd) } {
        let _ = ready.send(Err(error));
        return;
    }
    let _ = ready.send(Ok(()));
    let mut message = MSG::default();
    while unsafe { GetMessageW(&mut message, None, 0, 0) }.0 > 0 {
        unsafe { DispatchMessageW(&message) };
    }
}

fn create_window() -> windows::core::Result<HWND> {
    let module = unsafe { GetModuleHandleW(PCWSTR::null())? };
    let instance = HINSTANCE(module.0);
    let class_name = w!("DesktopArcUserClipboard");
    let class = WNDCLASSW {
        lpfnWndProc: Some(window_proc),
        hInstance: instance,
        lpszClassName: class_name,
        ..Default::default()
    };
    if unsafe { RegisterClassW(&class) } == 0 {
        return Err(windows::core::Error::from_win32());
    }
    unsafe {
        CreateWindowExW(
            WINDOW_EX_STYLE(0),
            class_name,
            w!("DesktopArc User Clipboard"),
            WINDOW_STYLE(0),
            0,
            0,
            0,
            0,
            Some(HWND_MESSAGE),
            None,
            Some(instance),
            None,
        )
    }
}

unsafe extern "system" fn window_proc(hwnd: HWND, message: u32, wparam: WPARAM, lparam: LPARAM) -> LRESULT {
    if message != WM_CLIPBOARDUPDATE {
        return unsafe { DefWindowProcW(hwnd, message, wparam, lparam) };
    }
    if let Some(files) = read_files(hwnd).filter(|files| files.copy != LAST_COPY.get()) {
        LAST_COPY.set(files.copy);
        COPIES.with(|cell| {
            let _ = cell.get().expect("the sender is set before the window exists").send(files);
        });
    }
    LRESULT(0)
}

/// The copied files on the clipboard, if it holds files.
fn read_files(hwnd: HWND) -> Option<ClipboardFiles> {
    if unsafe { IsClipboardFormatAvailable(CF_HDROP) }.is_err() {
        return None;
    }
    if !open(hwnd) {
        tracing::warn!("the clipboard stayed busy, the copied files are not offered");
        return None;
    }
    let paths = match unsafe { GetClipboardData(CF_HDROP) } {
        Ok(handle) => paths(HDROP(handle.0)),
        Err(error) => {
            tracing::warn!(%error, "the copied files cannot be read from the clipboard");
            Vec::new()
        }
    };
    // Read after the data, since File Explorer renders it on request.
    let copy = unsafe { GetClipboardSequenceNumber() } as u64;
    unsafe {
        let _ = CloseClipboard();
    }
    (!paths.is_empty()).then_some(ClipboardFiles { copy, paths })
}

fn paths(drop: HDROP) -> Vec<String> {
    let count = unsafe { DragQueryFileW(drop, u32::MAX, None) };
    (0..count)
        .map(|index| {
            let length = unsafe { DragQueryFileW(drop, index, None) } as usize;
            let mut path = vec![0u16; length + 1];
            let copied = unsafe { DragQueryFileW(drop, index, Some(&mut path)) } as usize;
            String::from_utf16_lossy(&path[..copied])
        })
        .collect()
}

fn open(hwnd: HWND) -> bool {
    for _ in 0..OPEN_ATTEMPTS {
        if unsafe { OpenClipboard(Some(hwnd)) }.is_ok() {
            return true;
        }
        std::thread::sleep(OPEN_RETRY_DELAY);
    }
    false
}
