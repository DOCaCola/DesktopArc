// SPDX-License-Identifier: MPL-2.0

//! Processes the service starts in the console session, the agent and the
//! user helper, design document 04.

use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
use std::time::Duration;

use windows::Win32::Foundation::{HANDLE, WAIT_OBJECT_0};
use windows::Win32::System::Environment::{CreateEnvironmentBlock, DestroyEnvironmentBlock};
use windows::Win32::System::Threading::{
    CREATE_NO_WINDOW, CREATE_UNICODE_ENVIRONMENT, CreateProcessAsUserW, PROCESS_INFORMATION, STARTUPINFOW,
    TerminateProcess, WaitForSingleObject,
};
use windows::core::{HSTRING, PCWSTR, PWSTR};

pub struct ChildProcess {
    handle: OwnedHandle,
    pub pid: u32,
}

impl ChildProcess {
    pub fn raw(&self) -> HANDLE {
        HANDLE(self.handle.as_raw_handle())
    }

    pub fn wait(&self, timeout: Duration) -> bool {
        unsafe { WaitForSingleObject(self.raw(), timeout.as_millis() as u32) == WAIT_OBJECT_0 }
    }

    pub fn terminate(&self) {
        if let Err(error) = unsafe { TerminateProcess(self.raw(), 1) } {
            tracing::error!(%error, "TerminateProcess failed");
        }
    }
}

/// Which environment the new process gets.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Environment {
    /// The service's own.
    Service,
    /// The environment of the token's user, with that user's profile folders.
    TokenUser,
}

/// Starts the executable of this name next to the service's own, with a
/// primary token whose session ID names the console session, on that
/// session's default desktop and without a window.
pub fn spawn(
    token: &OwnedHandle,
    executable_name: &str,
    arguments: &[String],
    environment: Environment,
) -> anyhow::Result<ChildProcess> {
    let executable = std::env::current_exe()?.with_file_name(executable_name);
    let command_line = std::iter::once(executable.to_string_lossy().into_owned())
        .chain(arguments.iter().cloned())
        .map(|argument| quote(&argument))
        .collect::<Vec<_>>()
        .join(" ");
    let mut command_line: Vec<u16> = command_line.encode_utf16().chain([0]).collect();
    let mut desktop: Vec<u16> = r"winsta0\default".encode_utf16().chain([0]).collect();
    let token_handle = HANDLE(token.as_raw_handle());

    let mut block = std::ptr::null_mut();
    if environment == Environment::TokenUser {
        unsafe { CreateEnvironmentBlock(&mut block, Some(token_handle), false)? };
    }
    let startup = STARTUPINFOW {
        cb: std::mem::size_of::<STARTUPINFOW>() as u32,
        lpDesktop: PWSTR(desktop.as_mut_ptr()),
        ..Default::default()
    };
    let mut information = PROCESS_INFORMATION::default();
    let created = unsafe {
        CreateProcessAsUserW(
            Some(token_handle),
            &HSTRING::from(executable.as_os_str()),
            Some(PWSTR(command_line.as_mut_ptr())),
            None,
            None,
            false,
            CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
            (!block.is_null()).then_some(block.cast_const()),
            PCWSTR::null(),
            &startup,
            &mut information,
        )
    };
    if !block.is_null() {
        let _ = unsafe { DestroyEnvironmentBlock(block) };
    }
    created?;
    let process = unsafe { OwnedHandle::from_raw_handle(information.hProcess.0) };
    drop(unsafe { OwnedHandle::from_raw_handle(information.hThread.0) });
    Ok(ChildProcess { handle: process, pid: information.dwProcessId })
}

/// Quotes one argument for `CommandLineToArgvW`. Backslashes are literal
/// except before a quote, where each one needs a second backslash.
fn quote(argument: &str) -> String {
    let mut quoted = String::from('"');
    let mut backslashes = 0usize;
    for character in argument.chars() {
        if character == '\\' {
            backslashes += 1;
            continue;
        }
        let escapes = if character == '"' { backslashes * 2 + 1 } else { backslashes };
        quoted.extend(std::iter::repeat_n('\\', escapes));
        quoted.push(character);
        backslashes = 0;
    }
    quoted.extend(std::iter::repeat_n('\\', backslashes * 2));
    quoted.push('"');
    quoted
}
