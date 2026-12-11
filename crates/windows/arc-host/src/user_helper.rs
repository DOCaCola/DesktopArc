// SPDX-License-Identifier: MPL-2.0

//! Supervision of the arc-user helper, design documents 04 and 16.
//!
//! While a user is signed in at the console, the service keeps one helper
//! running in the console session with that user's token, which
//! `WTSQueryUserToken` returns without elevation. Its pipes admit SYSTEM and
//! that user. The helper ends when the user signs out, and the supervisor
//! starts a new one when a user signs in, checking every two seconds.

use std::fs::File;
use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use anyhow::Context;
use arc_ipc_win::pipe::{Direction, PipeServer, pipe_name};
use arc_ipc_win::security::SecurityDescriptor;
use arc_proto::framing::{read_message, write_message};
use arc_proto::v1::user_command::Body as Command;
use arc_proto::v1::user_event::Body as Event;
use arc_proto::v1::{UserCommand, UserEvent, UserReady};
use crossbeam_channel::{Receiver, Sender, select};
use windows::Win32::Foundation::{HANDLE, HLOCAL, LocalFree};
use windows::Win32::Security::Authorization::ConvertSidToStringSidW;
use windows::Win32::Security::{GetTokenInformation, TOKEN_USER, TokenUser};
use windows::Win32::System::RemoteDesktop::{WTSGetActiveConsoleSessionId, WTSQueryUserToken};
use windows::core::PWSTR;

use crate::agent::NO_CONSOLE_SESSION;
use crate::process::{self, Environment};

/// How often the supervisor looks for a signed-in user while none is.
const USER_POLL: Duration = Duration::from_secs(2);

/// Time the helper has to connect both pipes.
const CONNECT_TIMEOUT: Duration = Duration::from_secs(10);

/// Time the helper has to exit after the shutdown command.
const SHUTDOWN_TIMEOUT: Duration = Duration::from_secs(3);

/// A helper that ran this long resets the restart delay.
const STABLE_UPTIME: Duration = Duration::from_secs(60);

const MAX_RESTART_DELAY: Duration = Duration::from_secs(30);

/// What the supervisor reports to the host loop.
pub enum UserNotice {
    Started(UserReady),
    Event(Event),
    /// The helper exited, for example because the user signed out.
    Stopped,
}

/// Sends commands to whichever helper runs. Commands sent while none runs
/// are dropped when the next one connects, and the host loop sends the
/// session's state again after `Started`.
#[derive(Clone)]
pub struct UserCommands(Sender<UserCommand>);

impl UserCommands {
    pub fn send(&self, body: Command) {
        let _ = self.0.send(UserCommand { body: Some(body) });
    }
}

pub struct UserSupervisor {
    commands: UserCommands,
    stop: Sender<()>,
    thread: JoinHandle<()>,
}

impl UserSupervisor {
    pub fn start(notices: Sender<UserNotice>) -> anyhow::Result<UserSupervisor> {
        let (command_tx, command_rx) = crossbeam_channel::unbounded();
        let (stop_tx, stop_rx) = crossbeam_channel::bounded(1);
        let channels = Channels { notices, commands: command_rx, stop: stop_rx };
        let thread = std::thread::Builder::new().name("user-supervisor".into()).spawn(move || supervise(&channels))?;
        Ok(UserSupervisor { commands: UserCommands(command_tx), stop: stop_tx, thread })
    }

    pub fn commands(&self) -> UserCommands {
        self.commands.clone()
    }

    /// Shuts the running helper down and waits for the supervisor thread.
    pub fn stop(self) {
        let _ = self.stop.send(());
        let _ = self.thread.join();
    }
}

struct Channels {
    notices: Sender<UserNotice>,
    commands: Receiver<UserCommand>,
    stop: Receiver<()>,
}

/// Why a helper instance ended.
enum Exit {
    /// The service stops.
    Stop,
    /// Another session took the console.
    SessionChanged,
    /// The helper exited or its pipes broke.
    HelperEnded,
}

fn supervise(channels: &Channels) {
    let mut failures = 0u32;
    loop {
        let session = unsafe { WTSGetActiveConsoleSessionId() };
        let token = (session != NO_CONSOLE_SESSION).then(|| user_token(session)).and_then(Result::ok);
        let Some(token) = token else {
            select! {
                recv(channels.stop) -> _ => return,
                default(USER_POLL) => {}
            }
            continue;
        };
        let started = Instant::now();
        let exit = run_helper(channels, session, &token);
        let _ = channels.notices.send(UserNotice::Stopped);
        match exit {
            Ok(Exit::Stop) => return,
            Ok(Exit::SessionChanged) => {
                failures = 0;
                continue;
            }
            Ok(Exit::HelperEnded) => tracing::info!(session, "user helper ended"),
            Err(error) => tracing::error!(session, "user helper failed: {error:#}"),
        }
        if started.elapsed() >= STABLE_UPTIME {
            failures = 0;
        }
        let delay = Duration::from_secs(1u64 << failures.min(5)).min(MAX_RESTART_DELAY);
        failures += 1;
        select! {
            recv(channels.stop) -> _ => return,
            default(delay) => {}
        }
    }
}

/// The primary token of the user signed in to this session. Fails while nobody is.
fn user_token(session: u32) -> windows::core::Result<OwnedHandle> {
    let mut token = HANDLE::default();
    unsafe { WTSQueryUserToken(session, &mut token)? };
    Ok(unsafe { OwnedHandle::from_raw_handle(token.0) })
}

/// The SID of the token's user as a string such as `S-1-5-21-…`.
fn token_user_sid(token: &OwnedHandle) -> anyhow::Result<String> {
    let handle = HANDLE(token.as_raw_handle());
    let mut size = 0u32;
    let _ = unsafe { GetTokenInformation(handle, TokenUser, None, 0, &mut size) };
    // u64 elements keep the buffer aligned for TOKEN_USER.
    let mut buffer = vec![0u64; (size as usize).div_ceil(8)];
    unsafe { GetTokenInformation(handle, TokenUser, Some(buffer.as_mut_ptr().cast()), size, &mut size)? };
    let user = unsafe { &*buffer.as_ptr().cast::<TOKEN_USER>() };
    let mut text = PWSTR::null();
    unsafe { ConvertSidToStringSidW(user.User.Sid, &mut text)? };
    let sid = unsafe { text.to_string() };
    unsafe { LocalFree(Some(HLOCAL(text.0.cast()))) };
    Ok(sid?)
}

/// Runs one helper until it ends, the console session changes, or the service stops.
fn run_helper(channels: &Channels, session: u32, token: &OwnedHandle) -> anyhow::Result<Exit> {
    let security = SecurityDescriptor::system_and_account(&token_user_sid(token)?)?;
    let suffix = arc_ipc_win::unique_suffix();
    let command_pipe = PipeServer::create(&pipe_name(&suffix, "user-commands"), Direction::ToAgent, &security)?;
    let event_pipe = PipeServer::create(&pipe_name(&suffix, "user-events"), Direction::ToService, &security)?;
    let arguments = vec![
        "--command-pipe".into(),
        command_pipe.name().into(),
        "--event-pipe".into(),
        event_pipe.name().into(),
        "--service-pid".into(),
        std::process::id().to_string(),
    ];
    let process = process::spawn(token, "arc-user.exe", &arguments, Environment::TokenUser)?;
    tracing::info!(session, pid = process.pid, "user helper started");
    let mut commands = command_pipe.accept(process.pid, process.raw(), CONNECT_TIMEOUT).context("command pipe")?;
    let events = event_pipe.accept(process.pid, process.raw(), CONNECT_TIMEOUT).context("event pipe")?;

    // Commands for an earlier instance belong to its state, which is gone.
    while channels.commands.try_recv().is_ok() {}

    let (reader_done_tx, reader_done_rx) = crossbeam_channel::bounded::<()>(1);
    let notices = channels.notices.clone();
    let reader = std::thread::Builder::new().name("user-events".into()).spawn(move || {
        read_events(events, &notices);
        drop(reader_done_tx);
    })?;

    let tick = crossbeam_channel::tick(Duration::from_secs(1));
    let exit = loop {
        select! {
            recv(channels.commands) -> command => {
                let Ok(command) = command else { break Exit::Stop };
                if let Err(error) = write_message(&mut commands, &command) {
                    tracing::warn!(%error, "user helper command pipe failed");
                    break Exit::HelperEnded;
                }
            }
            recv(reader_done_rx) -> _ => break Exit::HelperEnded,
            recv(channels.stop) -> _ => break Exit::Stop,
            recv(tick) -> _ => {
                if unsafe { WTSGetActiveConsoleSessionId() } != session {
                    break Exit::SessionChanged;
                }
            }
        }
    };

    let shutdown = UserCommand { body: Some(Command::Shutdown(true)) };
    let _ = write_message(&mut commands, &shutdown);
    drop(commands);
    if !process.wait(SHUTDOWN_TIMEOUT) {
        tracing::warn!(pid = process.pid, "user helper did not exit, terminating it");
        process.terminate();
    }
    let _ = reader.join();
    Ok(exit)
}

fn read_events(mut pipe: File, notices: &Sender<UserNotice>) {
    loop {
        match read_message::<_, UserEvent>(&mut pipe) {
            Ok(Some(UserEvent { body: Some(Event::Ready(ready)) })) => {
                let _ = notices.send(UserNotice::Started(ready));
            }
            Ok(Some(UserEvent { body: Some(event) })) => {
                let _ = notices.send(UserNotice::Event(event));
            }
            Ok(Some(UserEvent { body: None })) => {}
            Ok(None) => return,
            Err(error) => {
                tracing::warn!(%error, "user helper event pipe failed");
                return;
            }
        }
    }
}
