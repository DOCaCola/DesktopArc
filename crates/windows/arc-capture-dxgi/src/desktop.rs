// SPDX-License-Identifier: MPL-2.0

//! The input desktop. Windows switches desktops for UAC prompts, the lock
//! screen, and sign-in, and a thread only captures and injects input on the
//! desktop it is attached to.

use windows::Win32::Foundation::HANDLE;
use windows::Win32::System::StationsAndDesktops::{
    CloseDesktop, DESKTOP_ACCESS_FLAGS, DESKTOP_CONTROL_FLAGS, DESKTOP_READOBJECTS, GetUserObjectInformationW, HDESK,
    OpenInputDesktop, SetThreadDesktop, UOI_NAME,
};

/// Generic all access for a desktop handle.
const DESKTOP_GENERIC_ALL: DESKTOP_ACCESS_FLAGS = DESKTOP_ACCESS_FLAGS(0x1000_0000);

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DesktopInfo {
    pub name: String,
    /// The Winlogon desktop of the lock screen, sign-in, and UAC prompts, or
    /// the screen saver. Clipboard sharing pauses there.
    pub secure: bool,
}

impl DesktopInfo {
    fn from_name(name: String) -> DesktopInfo {
        let secure = !name.eq_ignore_ascii_case("Default");
        DesktopInfo { name, secure }
    }
}

fn desktop_name(desktop: HDESK) -> windows::core::Result<String> {
    let mut buffer = [0u16; 256];
    let mut needed = 0u32;
    unsafe {
        GetUserObjectInformationW(
            HANDLE(desktop.0),
            UOI_NAME,
            Some(buffer.as_mut_ptr().cast()),
            std::mem::size_of_val(&buffer) as u32,
            Some(&mut needed),
        )?;
    }
    let end = buffer.iter().position(|&unit| unit == 0).unwrap_or(buffer.len());
    Ok(String::from_utf16_lossy(&buffer[..end]))
}

/// Name of the current input desktop.
pub fn input_desktop() -> windows::core::Result<DesktopInfo> {
    unsafe {
        let desktop = OpenInputDesktop(DESKTOP_CONTROL_FLAGS(0), false, DESKTOP_READOBJECTS)?;
        let name = desktop_name(desktop);
        let _ = CloseDesktop(desktop);
        Ok(DesktopInfo::from_name(name?))
    }
}

/// Attaches the calling thread to the current input desktop. The handle stays
/// open while the thread uses the desktop. A thread with windows or hooks
/// cannot switch, so only capture and input threads call this.
pub fn attach_to_input_desktop() -> windows::core::Result<DesktopInfo> {
    unsafe {
        let desktop = OpenInputDesktop(DESKTOP_CONTROL_FLAGS(0), false, DESKTOP_GENERIC_ALL)?;
        if let Err(error) = SetThreadDesktop(desktop) {
            let _ = CloseDesktop(desktop);
            return Err(error);
        }
        Ok(DesktopInfo::from_name(desktop_name(desktop)?))
    }
}
