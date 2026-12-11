// SPDX-License-Identifier: MPL-2.0

//! Supervision of arc-agent, design document 04.
//!
//! The service starts one agent in the active console session with a copy
//! of its own SYSTEM token. Each agent instance gets a fresh pair of pipes
//! and a fresh frame ring with random names that admit SYSTEM only. The
//! supervisor restarts an agent that exits, with a growing delay, and moves
//! the agent when the console session changes, for example after fast user
//! switching.

use std::collections::HashMap;
use std::fs::File;
use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use anyhow::Context;
use arc_display_vdd::device::VddDevice;
use arc_ipc_win::pipe::{Direction, PipeServer, pipe_name};
use arc_ipc_win::ring::{DEFAULT_CAPACITY, FrameRecord, RecordKind, RingConsumer};
use arc_ipc_win::security::SecurityDescriptor;
use arc_proto::framing::{read_message, write_message};
use arc_proto::v1::agent_command::Body as Command;
use arc_proto::v1::agent_event::Body as Event;
use arc_proto::v1::{AgentCommand, AgentEvent, AgentReady, Codec};
use arc_transport::{AudioPacket, MediaSender, VideoCodec, VideoFrame};
use crossbeam_channel::{Receiver, Sender, select};
use windows::Win32::Foundation::{HANDLE, WAIT_OBJECT_0};
use windows::Win32::Security::{
    DuplicateTokenEx, SecurityImpersonation, SetTokenInformation, TOKEN_ALL_ACCESS, TOKEN_DUPLICATE, TokenPrimary,
    TokenSessionId,
};
use windows::Win32::System::RemoteDesktop::WTSGetActiveConsoleSessionId;
use windows::Win32::System::Threading::{
    CREATE_NO_WINDOW, CreateProcessAsUserW, GetCurrentProcess, OpenProcessToken, PROCESS_INFORMATION, STARTUPINFOW,
    TerminateProcess, WaitForSingleObject,
};
use windows::core::{HSTRING, PCWSTR, PWSTR};

/// `WTSGetActiveConsoleSessionId` returns this while no session is attached
/// to the console, for example during a session switch.
const NO_CONSOLE_SESSION: u32 = 0xFFFF_FFFF;

/// Time the agent has to connect both pipes.
const CONNECT_TIMEOUT: Duration = Duration::from_secs(10);

/// Time the agent has to exit after the shutdown command.
const SHUTDOWN_TIMEOUT: Duration = Duration::from_secs(3);

/// An agent that ran this long resets the restart delay.
const STABLE_UPTIME: Duration = Duration::from_secs(60);

const MAX_RESTART_DELAY: Duration = Duration::from_secs(30);

/// What the supervisor reports to the host loop.
pub enum AgentNotice {
    /// A new agent instance is ready.
    Started(AgentReady),
    Event(Event),
    /// The agent instance exited or lost its pipes.
    Stopped,
}

/// Sends commands to whichever agent instance runs. Commands sent while no
/// agent runs are dropped when the next one connects, and the host loop
/// sends the session's state again after `Started`.
#[derive(Clone)]
pub struct AgentCommands(Sender<AgentCommand>);

impl AgentCommands {
    pub fn send(&self, body: Command) {
        let _ = self.0.send(AgentCommand { body: Some(body) });
    }
}

/// Hands encoded media from the frame ring to the session's transport.
#[derive(Default)]
pub struct MediaSink {
    sender: Mutex<Option<MediaSender>>,
    video_bytes: Mutex<HashMap<u32, u64>>,
}

impl MediaSink {
    pub fn attach(&self, sender: MediaSender) {
        *self.sender.lock().expect("media sender lock") = Some(sender);
    }

    pub fn detach(&self) {
        *self.sender.lock().expect("media sender lock") = None;
        self.video_bytes.lock().expect("byte counter lock").clear();
    }

    /// Video bytes of a display since the last call, for the actual bitrate.
    pub fn take_video_bytes(&self, display: u32) -> u64 {
        self.video_bytes.lock().expect("byte counter lock").remove(&display).unwrap_or(0)
    }

    /// Without an attached session the record is dropped. The host requests
    /// a keyframe when it attaches a session.
    fn deliver(&self, record: FrameRecord) {
        let sender = self.sender.lock().expect("media sender lock");
        let Some(sender) = sender.as_ref() else {
            return;
        };
        let sent = match record.kind {
            RecordKind::Video => {
                let display = u32::from(record.display);
                *self.video_bytes.lock().expect("byte counter lock").entry(display).or_default() +=
                    record.data.len() as u64;
                let codec = if record.codec == Codec::Hevc as i32 as u8 { VideoCodec::Hevc } else { VideoCodec::H264 };
                sender.write_video(VideoFrame { display, codec, capture_us: record.capture_us, data: record.data })
            }
            RecordKind::Audio => sender.write_audio(AudioPacket { capture_us: record.capture_us, data: record.data }),
        };
        if let Err(error) = sent {
            tracing::debug!(%error, "media dropped");
        }
    }
}

/// Settings every agent instance starts with.
#[derive(Clone, Debug)]
pub struct AgentSettings {
    pub log_dir: PathBuf,
    pub openh264: Option<PathBuf>,
    /// Render endpoint ID from the host settings that carries the microphone.
    pub microphone_endpoint: Option<String>,
}

pub struct Supervisor {
    commands: AgentCommands,
    media: Arc<MediaSink>,
    stop: Sender<()>,
    thread: JoinHandle<()>,
}

impl Supervisor {
    pub fn start(
        settings: AgentSettings,
        notices: Sender<AgentNotice>,
        session_changes: Receiver<()>,
    ) -> anyhow::Result<Supervisor> {
        let (command_tx, command_rx) = crossbeam_channel::unbounded();
        let (stop_tx, stop_rx) = crossbeam_channel::bounded(1);
        let media = Arc::new(MediaSink::default());
        let channels = Channels { notices, commands: command_rx, stop: stop_rx, session_changes, media: media.clone() };
        let thread = std::thread::Builder::new()
            .name("agent-supervisor".into())
            .spawn(move || supervise(&settings, &channels))?;
        Ok(Supervisor { commands: AgentCommands(command_tx), media, stop: stop_tx, thread })
    }

    pub fn commands(&self) -> AgentCommands {
        self.commands.clone()
    }

    pub fn media(&self) -> Arc<MediaSink> {
        self.media.clone()
    }

    /// Shuts the running agent down and waits for the supervisor thread.
    pub fn stop(self) {
        let _ = self.stop.send(());
        let _ = self.thread.join();
    }
}

struct Channels {
    notices: Sender<AgentNotice>,
    commands: Receiver<AgentCommand>,
    stop: Receiver<()>,
    session_changes: Receiver<()>,
    media: Arc<MediaSink>,
}

/// Why an agent instance ended.
enum Exit {
    /// The service stops.
    Stop,
    /// Another session took the console.
    SessionChanged,
    /// The agent exited or its pipes broke.
    AgentEnded,
}

fn supervise(settings: &AgentSettings, channels: &Channels) {
    let mut failures = 0u32;
    loop {
        let session = unsafe { WTSGetActiveConsoleSessionId() };
        if session == NO_CONSOLE_SESSION {
            select! {
                recv(channels.stop) -> _ => return,
                recv(channels.session_changes) -> _ => {}
                default(Duration::from_secs(1)) => {}
            }
            continue;
        }
        let started = Instant::now();
        let exit = run_agent(settings, channels, session);
        let _ = channels.notices.send(AgentNotice::Stopped);
        match exit {
            Ok(Exit::Stop) => return,
            Ok(Exit::SessionChanged) => {
                tracing::info!(session, "console session changed, moving the agent");
                failures = 0;
                continue;
            }
            Ok(Exit::AgentEnded) => tracing::warn!(session, "agent ended"),
            Err(error) => tracing::error!(session, "agent failed: {error:#}"),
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

/// Runs one agent instance until it ends, the console session changes, or the service stops.
fn run_agent(settings: &AgentSettings, channels: &Channels, session: u32) -> anyhow::Result<Exit> {
    let suffix = arc_ipc_win::unique_suffix();
    let security = SecurityDescriptor::system_only()?;
    let command_pipe = PipeServer::create(&pipe_name(&suffix, "commands"), Direction::ToAgent, &security)?;
    let event_pipe = PipeServer::create(&pipe_name(&suffix, "events"), Direction::ToService, &security)?;
    let mut ring = RingConsumer::create(&suffix, DEFAULT_CAPACITY, &security)?;
    let vdd = VddDevice::find().unwrap_or_else(|error| {
        tracing::warn!(%error, "VDD lookup failed");
        None
    });
    let process = spawn_agent(settings, session, &suffix, command_pipe.name(), event_pipe.name(), vdd.as_ref())?;
    tracing::info!(session, pid = process.pid, "agent started");
    let mut commands = command_pipe.accept(process.pid, process.raw(), CONNECT_TIMEOUT).context("command pipe")?;
    let events = event_pipe.accept(process.pid, process.raw(), CONNECT_TIMEOUT).context("event pipe")?;

    // Commands for an earlier instance belong to its state, which is gone.
    while channels.commands.try_recv().is_ok() {}

    let (reader_done_tx, reader_done_rx) = crossbeam_channel::bounded::<()>(1);
    let notices = channels.notices.clone();
    let reader = std::thread::Builder::new().name("agent-events".into()).spawn(move || {
        read_events(events, &notices);
        drop(reader_done_tx);
    })?;

    let ring_stop = Arc::new(AtomicBool::new(false));
    let ring_thread = {
        let ring_stop = ring_stop.clone();
        let media = channels.media.clone();
        std::thread::Builder::new().name("frame-ring".into()).spawn(move || {
            while !ring_stop.load(Ordering::Relaxed) {
                ring.wait(50);
                while let Some(record) = ring.pop() {
                    media.deliver(record);
                }
            }
        })?
    };

    let tick = crossbeam_channel::tick(Duration::from_secs(1));
    let exit = loop {
        select! {
            recv(channels.commands) -> command => {
                let Ok(command) = command else { break Exit::Stop };
                if let Err(error) = write_message(&mut commands, &command) {
                    tracing::warn!(%error, "command pipe failed");
                    break Exit::AgentEnded;
                }
            }
            recv(reader_done_rx) -> _ => break Exit::AgentEnded,
            recv(channels.stop) -> _ => break Exit::Stop,
            recv(channels.session_changes) -> _ => {
                if unsafe { WTSGetActiveConsoleSessionId() } != session {
                    break Exit::SessionChanged;
                }
            }
            recv(tick) -> _ => {
                if unsafe { WTSGetActiveConsoleSessionId() } != session {
                    break Exit::SessionChanged;
                }
            }
        }
    };

    let shutdown = AgentCommand { body: Some(Command::Shutdown(true)) };
    let _ = write_message(&mut commands, &shutdown);
    drop(commands);
    if !process.wait(SHUTDOWN_TIMEOUT) {
        tracing::warn!(pid = process.pid, "agent did not exit, terminating it");
        process.terminate();
    }
    ring_stop.store(true, Ordering::Relaxed);
    let _ = ring_thread.join();
    let _ = reader.join();
    Ok(exit)
}

fn read_events(mut pipe: File, notices: &Sender<AgentNotice>) {
    loop {
        match read_message::<_, AgentEvent>(&mut pipe) {
            Ok(Some(AgentEvent { body: Some(Event::Ready(ready)) })) => {
                let _ = notices.send(AgentNotice::Started(ready));
            }
            Ok(Some(AgentEvent { body: Some(event) })) => {
                let _ = notices.send(AgentNotice::Event(event));
            }
            Ok(Some(AgentEvent { body: None })) => {}
            Ok(None) => return,
            Err(error) => {
                tracing::warn!(%error, "event pipe failed");
                return;
            }
        }
    }
}

struct AgentProcess {
    handle: OwnedHandle,
    pid: u32,
}

impl AgentProcess {
    fn raw(&self) -> HANDLE {
        HANDLE(self.handle.as_raw_handle())
    }

    fn wait(&self, timeout: Duration) -> bool {
        unsafe { WaitForSingleObject(self.raw(), timeout.as_millis() as u32) == WAIT_OBJECT_0 }
    }

    fn terminate(&self) {
        if let Err(error) = unsafe { TerminateProcess(self.raw(), 1) } {
            tracing::error!(%error, "TerminateProcess failed");
        }
    }
}

/// Starts arc-agent in the console session with a primary copy of the
/// service's SYSTEM token that carries the session ID.
fn spawn_agent(
    settings: &AgentSettings,
    session: u32,
    suffix: &str,
    command_pipe: &str,
    event_pipe: &str,
    vdd: Option<&VddDevice>,
) -> anyhow::Result<AgentProcess> {
    let mut own_token = HANDLE::default();
    unsafe { OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE, &mut own_token)? };
    let own_token = unsafe { OwnedHandle::from_raw_handle(own_token.0) };
    let mut token = HANDLE::default();
    unsafe {
        DuplicateTokenEx(
            HANDLE(own_token.as_raw_handle()),
            TOKEN_ALL_ACCESS,
            None,
            SecurityImpersonation,
            TokenPrimary,
            &mut token,
        )?;
    }
    let token = unsafe { OwnedHandle::from_raw_handle(token.0) };
    unsafe {
        SetTokenInformation(
            HANDLE(token.as_raw_handle()),
            TokenSessionId,
            (&session as *const u32).cast(),
            std::mem::size_of::<u32>() as u32,
        )?;
    }

    let executable = std::env::current_exe()?.with_file_name("arc-agent.exe");
    let mut arguments = vec![
        executable.to_string_lossy().into_owned(),
        "--command-pipe".into(),
        command_pipe.into(),
        "--event-pipe".into(),
        event_pipe.into(),
        "--ring".into(),
        suffix.into(),
        "--service-pid".into(),
        std::process::id().to_string(),
        "--log-dir".into(),
        settings.log_dir.to_string_lossy().into_owned(),
    ];
    if let Some(vdd) = vdd {
        arguments.extend(["--vdd-instance-id".into(), vdd.instance_id.clone()]);
    }
    if let Some(openh264) = &settings.openh264 {
        arguments.extend(["--openh264".into(), openh264.to_string_lossy().into_owned()]);
    }
    if let Some(endpoint) = &settings.microphone_endpoint {
        arguments.extend(["--microphone-endpoint".into(), endpoint.clone()]);
    }
    let command_line = arguments.iter().map(|argument| quote(argument)).collect::<Vec<_>>().join(" ");
    let mut command_line: Vec<u16> = command_line.encode_utf16().chain([0]).collect();
    let mut desktop: Vec<u16> = r"winsta0\default".encode_utf16().chain([0]).collect();

    let startup = STARTUPINFOW {
        cb: std::mem::size_of::<STARTUPINFOW>() as u32,
        lpDesktop: PWSTR(desktop.as_mut_ptr()),
        ..Default::default()
    };
    let mut information = PROCESS_INFORMATION::default();
    unsafe {
        CreateProcessAsUserW(
            Some(HANDLE(token.as_raw_handle())),
            &HSTRING::from(executable.as_os_str()),
            Some(PWSTR(command_line.as_mut_ptr())),
            None,
            None,
            false,
            CREATE_NO_WINDOW,
            None,
            PCWSTR::null(),
            &startup,
            &mut information,
        )?;
    }
    let process = unsafe { OwnedHandle::from_raw_handle(information.hProcess.0) };
    drop(unsafe { OwnedHandle::from_raw_handle(information.hThread.0) });
    Ok(AgentProcess { handle: process, pid: information.dwProcessId })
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
