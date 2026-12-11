// SPDX-License-Identifier: MPL-2.0

//! One-way named pipes. The service creates both pipes before it starts the
//! agent, and the agent connects as the client. Each side checks the process
//! ID on the other end, so a process that squats a pipe name gets nowhere.
//!
//! A request pipe serves short requests from processes the server does not
//! know in advance, one client after another. Its security descriptor
//! decides who may connect, and clients check the server's process ID.

use std::fs::File;
use std::io::{Read, Write};
use std::mem::ManuallyDrop;
use std::os::windows::io::FromRawHandle;
use std::time::{Duration, Instant};

use windows::Win32::Foundation::{
    CloseHandle, ERROR_PIPE_CONNECTED, GENERIC_READ, GENERIC_WRITE, HANDLE, WAIT_OBJECT_0,
};
use windows::Win32::Storage::FileSystem::{
    CreateFileW, FILE_FLAG_FIRST_PIPE_INSTANCE, FILE_FLAGS_AND_ATTRIBUTES, FILE_SHARE_NONE, FlushFileBuffers,
    OPEN_EXISTING, PIPE_ACCESS_DUPLEX, PIPE_ACCESS_INBOUND, PIPE_ACCESS_OUTBOUND, SECURITY_IDENTIFICATION,
    SECURITY_SQOS_PRESENT,
};
use windows::Win32::System::Pipes::{
    ConnectNamedPipe, CreateNamedPipeW, DisconnectNamedPipe, GetNamedPipeClientProcessId, GetNamedPipeServerProcessId,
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
        let handle = create_pipe(name, access, security)?;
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
    open_pipe(name, access.0, service_pid)
}

/// Connects to a request pipe and checks that the server is this process.
pub fn connect_request(name: &str, server_pid: u32) -> Result<File, IpcError> {
    open_pipe(name, (GENERIC_READ | GENERIC_WRITE).0, server_pid)
}

/// The only instance of a pipe, created before any other process can take the name.
fn create_pipe(
    name: &str,
    access: FILE_FLAGS_AND_ATTRIBUTES,
    security: &SecurityDescriptor,
) -> Result<HANDLE, IpcError> {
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
    Ok(handle)
}

fn open_pipe(name: &str, access: u32, server_pid: u32) -> Result<File, IpcError> {
    let handle = unsafe {
        CreateFileW(
            &HSTRING::from(name),
            access,
            FILE_SHARE_NONE,
            None,
            OPEN_EXISTING,
            SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
            None,
        )?
    };
    let file = unsafe { File::from_raw_handle(handle.0) };
    let mut found = 0u32;
    unsafe { GetNamedPipeServerProcessId(handle, &mut found)? };
    if found != server_pid {
        return Err(IpcError::WrongPeer { expected: server_pid, found });
    }
    Ok(file)
}

/// The server's end of a request pipe.
pub struct RequestPipe {
    handle: HANDLE,
}

// The handle is owned by this value and only used by one thread at a time.
unsafe impl Send for RequestPipe {}

impl RequestPipe {
    pub fn create(name: &str, security: &SecurityDescriptor) -> Result<RequestPipe, IpcError> {
        Ok(RequestPipe { handle: create_pipe(name, PIPE_ACCESS_DUPLEX, security)? })
    }

    /// Waits for the next client.
    pub fn accept(&self) -> Result<RequestConnection<'_>, IpcError> {
        match unsafe { ConnectNamedPipe(self.handle, None) } {
            Ok(()) => {}
            Err(error) if error.code() == ERROR_PIPE_CONNECTED.to_hresult() => {}
            Err(error) => return Err(error.into()),
        }
        Ok(RequestConnection { pipe: self, file: ManuallyDrop::new(unsafe { File::from_raw_handle(self.handle.0) }) })
    }
}

impl Drop for RequestPipe {
    fn drop(&mut self) {
        unsafe {
            let _ = CloseHandle(self.handle);
        }
    }
}

/// One client of a request pipe. Dropping it delivers what was written and
/// disconnects the client, so the pipe can accept the next one under the
/// same name.
pub struct RequestConnection<'a> {
    pipe: &'a RequestPipe,
    /// The pipe's handle for reading and writing, which `RequestPipe` closes.
    file: ManuallyDrop<File>,
}

impl Read for RequestConnection<'_> {
    fn read(&mut self, buffer: &mut [u8]) -> std::io::Result<usize> {
        self.file.read(buffer)
    }
}

impl Write for RequestConnection<'_> {
    fn write(&mut self, buffer: &[u8]) -> std::io::Result<usize> {
        self.file.write(buffer)
    }

    fn flush(&mut self) -> std::io::Result<()> {
        self.file.flush()
    }
}

impl Drop for RequestConnection<'_> {
    fn drop(&mut self) {
        unsafe {
            let _ = FlushFileBuffers(self.pipe.handle);
            let _ = DisconnectNamedPipe(self.pipe.handle);
        }
    }
}
