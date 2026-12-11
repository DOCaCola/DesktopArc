// SPDX-License-Identifier: MPL-2.0

//! The connection to the arc-host service, on a thread of its own.
//!
//! The thread connects to the service's pipe, names its Windows session,
//! and waits for accounts. For each, it tells LogonUI that the credentials
//! changed, waits for the result LogonUI reports, and sends it to the
//! service. Every wait also ends on the stop event, which `UnAdvise` sets,
//! so the thread never keeps LogonUI waiting. The pipe uses overlapped I/O
//! for the same reason.

use std::sync::Arc;
use std::thread::JoinHandle;
use std::time::Duration;

use arc_ipc_win::console::{PIPE_NAME, ProviderMessage, ServiceMessage};
use windows::Win32::Foundation::{
    CloseHandle, ERROR_BROKEN_PIPE, ERROR_IO_PENDING, GENERIC_READ, GENERIC_WRITE, HANDLE, WAIT_OBJECT_0, WAIT_TIMEOUT,
};
use windows::Win32::Storage::FileSystem::{
    CreateFileW, FILE_FLAG_OVERLAPPED, FILE_SHARE_NONE, OPEN_EXISTING, ReadFile, WriteFile,
};
use windows::Win32::System::Com::{COINIT_MULTITHREADED, CoInitializeEx, CoUninitialize};
use windows::Win32::System::IO::{CancelIoEx, GetOverlappedResult, OVERLAPPED};
use windows::Win32::System::RemoteDesktop::ProcessIdToSessionId;
use windows::Win32::System::Threading::{
    CreateEventW, GetCurrentProcessId, INFINITE, SetEvent, WaitForMultipleObjects, WaitForSingleObject,
};
use windows::Win32::UI::Shell::ICredentialProviderEvents;
use windows::core::{AgileReference, HSTRING};

use crate::provider::{Account, Shared};

/// Time between attempts to reach the service.
const RETRY: Duration = Duration::from_secs(2);

/// How long LogonUI gets to sign the account in. The service waits a little longer.
const RESULT_TIMEOUT: Duration = Duration::from_secs(50);

/// A Windows event object.
pub struct Event(HANDLE);

// Event handles work from any thread.
unsafe impl Send for Event {}
unsafe impl Sync for Event {}

impl Event {
    /// A manual-reset event, not set.
    pub fn new() -> windows::core::Result<Event> {
        unsafe { CreateEventW(None, true, false, None) }.map(Event)
    }

    pub fn handle(&self) -> HANDLE {
        self.0
    }
}

impl Drop for Event {
    fn drop(&mut self) {
        let _ = unsafe { CloseHandle(self.0) };
    }
}

/// The running connection thread.
pub struct Connection {
    stop: Arc<Event>,
    thread: JoinHandle<()>,
}

impl Connection {
    pub fn start(
        shared: Arc<Shared>,
        events: AgileReference<ICredentialProviderEvents>,
        context: usize,
    ) -> windows::core::Result<Connection> {
        let stop = Arc::new(Event::new()?);
        let thread_stop = stop.clone();
        let thread = std::thread::spawn(move || run(&shared, &events, context, &thread_stop));
        Ok(Connection { stop, thread })
    }

    /// Ends the thread and waits for it.
    pub fn stop(self) {
        let _ = unsafe { SetEvent(self.stop.handle()) };
        let _ = self.thread.join();
    }
}

fn run(shared: &Shared, events: &AgileReference<ICredentialProviderEvents>, context: usize, stop: &Event) {
    if unsafe { CoInitializeEx(None, COINIT_MULTITHREADED) }.is_err() {
        return;
    }
    if let Ok(events) = events.resolve() {
        let mut session = 0;
        if unsafe { ProcessIdToSessionId(GetCurrentProcessId(), &mut session) }.is_ok() {
            let link = Link { shared, events: &events, context, stop };
            while link.serve(session) && !link.stopped_within(RETRY) {}
        }
    }
    unsafe { CoUninitialize() };
}

struct Link<'a> {
    shared: &'a Shared,
    events: &'a ICredentialProviderEvents,
    context: usize,
    stop: &'a Event,
}

impl Link<'_> {
    /// Serves one connection to the service. Returns false once stopped,
    /// and true when the service is unreachable or the connection broke.
    fn serve(&self, session: u32) -> bool {
        let Ok(mut pipe) = Pipe::connect() else {
            return true;
        };
        if pipe.write(&ProviderMessage::Ready { session }).is_err() {
            return true;
        }
        loop {
            let line = match pipe.read_line(self.stop) {
                Ok(Some(line)) => line,
                Ok(None) => return false,
                Err(_) => return true,
            };
            let (signed_in, message) = match serde_json::from_str(&line) {
                Ok(ServiceMessage::SignIn { user_name, password }) => self.sign_in(Account { user_name, password }),
                Err(error) => (false, format!("the provider did not understand the request: {error}")),
            };
            if pipe.write(&ProviderMessage::Result { signed_in, message }).is_err() {
                return true;
            }
        }
    }

    /// Offers the account to LogonUI and waits for its result.
    fn sign_in(&self, account: Account) -> (bool, String) {
        self.shared.offer(account);
        if let Err(error) = unsafe { self.events.CredentialsChanged(self.context) } {
            self.shared.withdraw();
            return (false, format!("the sign-in screen did not take the account: {}", error.message()));
        }
        let handles = [self.shared.result_ready.handle(), self.stop.handle()];
        let waited = unsafe { WaitForMultipleObjects(&handles, false, RESULT_TIMEOUT.as_millis() as u32) };
        let outcome = match self.shared.take_result() {
            Some(result) => result,
            None if waited == WAIT_TIMEOUT => (false, "the sign-in screen did not submit the account".into()),
            None => (false, "the sign-in screen closed".into()),
        };
        // A failed sign-in leaves the tile, which goes once the account does.
        self.shared.withdraw();
        let _ = unsafe { self.events.CredentialsChanged(self.context) };
        outcome
    }

    fn stopped_within(&self, time: Duration) -> bool {
        let waited = unsafe { WaitForSingleObject(self.stop.handle(), time.as_millis() as u32) };
        waited == WAIT_OBJECT_0
    }
}

/// The client end of the service's pipe, with overlapped I/O.
struct Pipe {
    handle: HANDLE,
    io: Event,
    /// Bytes read after the last complete line.
    buffer: Vec<u8>,
}

impl Pipe {
    fn connect() -> windows::core::Result<Pipe> {
        let handle = unsafe {
            CreateFileW(
                &HSTRING::from(PIPE_NAME),
                (GENERIC_READ | GENERIC_WRITE).0,
                FILE_SHARE_NONE,
                None,
                OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED,
                None,
            )?
        };
        let pipe = Pipe { handle, io: Event::new()?, buffer: Vec::new() };
        Ok(pipe)
    }

    fn write(&mut self, message: &ProviderMessage) -> windows::core::Result<()> {
        let mut line = serde_json::to_vec(message)
            .map_err(|error| windows::core::Error::new(ERROR_BROKEN_PIPE.to_hresult(), error.to_string()))?;
        line.push(b'\n');
        let mut overlapped = OVERLAPPED { hEvent: self.io.handle(), ..Default::default() };
        let started = unsafe { WriteFile(self.handle, Some(&line), None, Some(&mut overlapped)) };
        if let Err(error) = started
            && error.code() != ERROR_IO_PENDING.to_hresult()
        {
            return Err(error);
        }
        let mut written = 0;
        unsafe { GetOverlappedResult(self.handle, &overlapped, &mut written, true) }
    }

    /// The next line, or None when the stop event was set first.
    fn read_line(&mut self, stop: &Event) -> windows::core::Result<Option<String>> {
        loop {
            if let Some(end) = self.buffer.iter().position(|&byte| byte == b'\n') {
                let line: Vec<u8> = self.buffer.drain(..=end).take(end).collect();
                return Ok(Some(String::from_utf8_lossy(&line).into_owned()));
            }
            let mut chunk = [0u8; 4096];
            let mut overlapped = OVERLAPPED { hEvent: self.io.handle(), ..Default::default() };
            let started = unsafe { ReadFile(self.handle, Some(&mut chunk), None, Some(&mut overlapped)) };
            if let Err(error) = started
                && error.code() != ERROR_IO_PENDING.to_hresult()
            {
                return Err(error);
            }
            let handles = [self.io.handle(), stop.handle()];
            let waited = unsafe { WaitForMultipleObjects(&handles, false, INFINITE) };
            let mut read = 0;
            if waited != WAIT_OBJECT_0 {
                // The read has to end before the chunk it writes to goes out of scope.
                let _ = unsafe { CancelIoEx(self.handle, Some(&overlapped)) };
                let _ = unsafe { GetOverlappedResult(self.handle, &overlapped, &mut read, true) };
                return Ok(None);
            }
            unsafe { GetOverlappedResult(self.handle, &overlapped, &mut read, false)? };
            if read == 0 {
                return Err(ERROR_BROKEN_PIPE.to_hresult().into());
            }
            self.buffer.extend_from_slice(&chunk[..read as usize]);
        }
    }
}

impl Drop for Pipe {
    fn drop(&mut self) {
        let _ = unsafe { CloseHandle(self.handle) };
    }
}
