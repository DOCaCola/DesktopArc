// SPDX-License-Identifier: MPL-2.0

//! One-way named pipes. The service creates both pipes before it starts the
//! agent, and the agent connects as the client. Each side checks the process
//! ID on the other end, so a process that squats a pipe name gets nowhere.

use std::fs::File;
use std::os::windows::io::FromRawHandle;
use std::time::{Duration, Instant};

use windows::Win32::Foundation::{
    CloseHandle, ERROR_PIPE_CONNECTED, GENERIC_READ, GENERIC_WRITE, HANDLE, WAIT_OBJECT_0,
};
use windows::Win32::Storage::FileSystem::{
    CreateFileW, FILE_FLAG_FIRST_PIPE_INSTANCE, FILE_FLAGS_AND_ATTRIBUTES, FILE_SHARE_NONE, OPEN_EXISTING,
    PIPE_ACCESS_INBOUND, PIPE_ACCESS_OUTBOUND, SECURITY_IDENTIFICATION, SECURITY_SQOS_PRESENT,
};
use windows::Win32::System::Pipes::{
    ConnectNamedPipe, CreateNamedPipeW, GetNamedPipeClientProcessId, GetNamedPipeServerProcessId,
    PIPE_REJECT_REMOTE_CLIENTS, PIPE_TYPE_BYTE, PIPE_WAIT,
};
use windows::Win32::System::Threading::WaitForSingleObject;
use windows::core::HSTRING;

use crate::IpcError;
use crate::security::SecurityDescriptor;

const BUFFER_SIZE: u32 = 256 * 1024;

/// Direction of a pipe as seen by the service.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Direction {
    /// The service writes and the agent reads, for commands.
    ToAgent,
    /// The agent writes and the service reads, for events.
    ToService,
}

pub fn pipe_name(suffix: &str, purpose: &str) -> String {
    format!(r"\\.\pipe\DesktopArc-{suffix}-{purpose}")
}

/// The service's end of a pipe before the agent connects.
pub struct PipeServer {
    name: String,
    handle: HANDLE,
    direction: Direction,
}

// The handle is owned by this value and only used by one thread at a time.
unsafe impl Send for PipeServer {}

impl PipeServer {
    pub fn create(name: &str, direction: Direction, security: &SecurityDescriptor) -> Result<PipeServer, IpcError> {
        let access = match direction {
            Direction::ToAgent => PIPE_ACCESS_OUTBOUND,
            Direction::ToService => PIPE_ACCESS_INBOUND,
        };
        let handle = unsafe {
            CreateNamedPipeW(
                &HSTRING::from(name),
                access | FILE_FLAG_FIRST_PIPE_INSTANCE,
                PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                1,
                BUFFER_SIZE,
                BUFFER_SIZE,
                0,
                Some(security.attributes()),
            )
        };
        if handle.is_invalid() {
            return Err(windows::core::Error::from_win32().into());
        }
        Ok(PipeServer { name: name.to_string(), handle, direction })
    }

    pub fn name(&self) -> &str {
        &self.name
    }

    /// Waits until the agent connects, or until `timeout` passes or the agent
    /// process exits, and checks that the client is the agent.
    pub fn accept(self, agent_pid: u32, agent_process: HANDLE, timeout: Duration) -> Result<File, IpcError> {
        let raw_handle = self.handle.0 as usize;
        let (done_tx, done_rx) = std::sync::mpsc::channel();
        std::thread::spawn(move || {
            let result = unsafe { ConnectNamedPipe(HANDLE(raw_handle as *mut _), None) };
            let connected = match result {
                Ok(()) => Ok(()),
                Err(error) if error.code() == ERROR_PIPE_CONNECTED.to_hresult() => Ok(()),
                Err(error) => Err(error),
            };
            let _ = done_tx.send(connected);
        });
        let deadline = Instant::now() + timeout;
        loop {
            match done_rx.recv_timeout(Duration::from_millis(100)) {
                Ok(result) => {
                    result?;
                    break;
                }
                Err(_) => {
                    let exited = unsafe { WaitForSingleObject(agent_process, 0) } == WAIT_OBJECT_0;
                    if exited || Instant::now() >= deadline {
                        self.unblock_connect();
                        let _ = done_rx.recv();
                        return Err(IpcError::ConnectTimeout);
                    }
                }
            }
        }
        let mut client_pid = 0u32;
        unsafe { GetNamedPipeClientProcessId(self.handle, &mut client_pid)? };
        if client_pid != agent_pid {
            return Err(IpcError::WrongPeer { expected: agent_pid, found: client_pid });
        }
        let file = unsafe { File::from_raw_handle(self.handle.0) };
        std::mem::forget(self);
        Ok(file)
    }

    /// Connects to the pipe from this process, which completes the pending
    /// `ConnectNamedPipe` so its thread can end.
    fn unblock_connect(&self) {
        let access = match self.direction {
            Direction::ToAgent => GENERIC_READ,
            Direction::ToService => GENERIC_WRITE,
        };
        let opened = unsafe {
            CreateFileW(
                &HSTRING::from(self.name.as_str()),
                access.0,
                FILE_SHARE_NONE,
                None,
                OPEN_EXISTING,
                FILE_FLAGS_AND_ATTRIBUTES(0),
                None,
            )
        };
        if let Ok(handle) = opened {
            unsafe {
                let _ = CloseHandle(handle);
            }
        }
    }
}

impl Drop for PipeServer {
    fn drop(&mut self) {
        unsafe {
            let _ = CloseHandle(self.handle);
        }
    }
}

/// Connects the agent to a pipe the service created and checks that the
/// server is the service process.
pub fn connect(name: &str, direction: Direction, service_pid: u32) -> Result<File, IpcError> {
    let access = match direction {
        Direction::ToAgent => GENERIC_READ,
        Direction::ToService => GENERIC_WRITE,
    };
    let handle = unsafe {
        CreateFileW(
            &HSTRING::from(name),
            access.0,
            FILE_SHARE_NONE,
            None,
            OPEN_EXISTING,
            SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
            None,
        )?
    };
    let file = unsafe { File::from_raw_handle(handle.0) };
    let mut server_pid = 0u32;
    unsafe { GetNamedPipeServerProcessId(handle, &mut server_pid)? };
    if server_pid != service_pid {
        return Err(IpcError::WrongPeer { expected: service_pid, found: server_pid });
    }
    Ok(file)
}
