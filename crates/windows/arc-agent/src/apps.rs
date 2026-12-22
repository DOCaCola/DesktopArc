// SPDX-License-Identifier: MPL-2.0

//! Names of the apps behind windows on the input desktop.

use std::ffi::c_void;
use std::path::{Path, PathBuf};

use windows::Win32::Foundation::{CloseHandle, HWND};
use windows::Win32::Storage::FileSystem::{GetFileVersionInfoSizeW, GetFileVersionInfoW, VerQueryValueW};
use windows::Win32::System::Threading::{
    OpenProcess, PROCESS_NAME_WIN32, PROCESS_QUERY_LIMITED_INFORMATION, QueryFullProcessImageNameW,
};
use windows::Win32::UI::Shell::{QUNS_RUNNING_D3D_FULL_SCREEN, SHQueryUserNotificationState};
use windows::Win32::UI::WindowsAndMessaging::{GetForegroundWindow, GetWindowThreadProcessId};
use windows::core::{HSTRING, PWSTR, w};

/// The path of a process's executable, `None` when the process ended or
/// refuses the query.
pub fn executable(process_id: u32) -> Option<PathBuf> {
    let process = unsafe { OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, process_id) }.ok()?;
    let mut path = [0u16; 1024];
    let mut length = path.len() as u32;
    let queried =
        unsafe { QueryFullProcessImageNameW(process, PROCESS_NAME_WIN32, PWSTR(path.as_mut_ptr()), &mut length) };
    unsafe {
        let _ = CloseHandle(process);
    }
    queried.ok()?;
    Some(PathBuf::from(String::from_utf16_lossy(&path[..length as usize])))
}

/// The process that owns a window.
pub fn window_process(window: HWND) -> u32 {
    let mut process_id = 0;
    unsafe { GetWindowThreadProcessId(window, Some(&mut process_id)) };
    process_id
}

/// The file name of a process's executable, or the process ID when the
/// process ended or refuses the query.
pub fn executable_name(process_id: u32) -> String {
    executable(process_id)
        .and_then(|path| path.file_name().map(|name| name.to_string_lossy().into_owned()))
        .unwrap_or_else(|| format!("process {process_id}"))
}

/// The app in the foreground while Windows reports a Direct3D app in
/// exclusive full screen, such as a game, by its file description or its
/// file name without the extension. Empty otherwise, since the busy state
/// that Windows also reports for any window covering the screen names apps
/// that never set a mode.
pub fn full_screen_app() -> String {
    let full_screen =
        unsafe { SHQueryUserNotificationState() }.is_ok_and(|state| state == QUNS_RUNNING_D3D_FULL_SCREEN);
    if !full_screen {
        return String::new();
    }
    let process_id = window_process(unsafe { GetForegroundWindow() });
    executable(process_id).map(|path| display_name(&path)).unwrap_or_default()
}

fn display_name(path: &Path) -> String {
    file_description(path)
        .unwrap_or_else(|| path.file_stem().map(|stem| stem.to_string_lossy().into_owned()).unwrap_or_default())
}

/// The `FileDescription` of the executable's version resource in its first
/// language, the name Task Manager shows for an app.
fn file_description(path: &Path) -> Option<String> {
    let file = HSTRING::from(path.as_os_str());
    let size = unsafe { GetFileVersionInfoSizeW(&file, None) };
    if size == 0 {
        return None;
    }
    let mut data = vec![0u8; size as usize];
    unsafe { GetFileVersionInfoW(&file, None, size, data.as_mut_ptr().cast()) }.ok()?;
    let block = data.as_ptr().cast::<c_void>();

    let mut translation: *mut c_void = std::ptr::null_mut();
    let mut length = 0u32;
    if !unsafe { VerQueryValueW(block, w!("\\VarFileInfo\\Translation"), &mut translation, &mut length) }.as_bool()
        || (length as usize) < 2 * std::mem::size_of::<u16>()
    {
        return None;
    }
    let (language, code_page) = unsafe {
        let words = translation.cast::<u16>();
        (words.read_unaligned(), words.add(1).read_unaligned())
    };

    let key = HSTRING::from(format!("\\StringFileInfo\\{language:04x}{code_page:04x}\\FileDescription"));
    let mut text: *mut c_void = std::ptr::null_mut();
    let mut characters = 0u32;
    if !unsafe { VerQueryValueW(block, &key, &mut text, &mut characters) }.as_bool() {
        return None;
    }
    let units = unsafe { std::slice::from_raw_parts(text.cast::<u16>(), characters as usize) };
    let description = String::from_utf16_lossy(units);
    let description = description.trim_end_matches('\0').trim();
    (!description.is_empty()).then(|| description.to_owned())
}
