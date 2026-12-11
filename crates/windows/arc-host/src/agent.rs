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
use arc_proto::Message;
use arc_proto::channel::Channel;
use arc_proto::framing::{read_message, write_message};
use arc_proto::v1::agent_command::Body as Command;
use arc_proto::v1::agent_event::Body as Event;
use arc_proto::v1::control_message::Body;
use arc_proto::v1::{AgentCommand, AgentEvent, AgentReady, AudioFormat, Codec, ControlMessage};
use arc_transport::{AudioPacket, MediaSender, VideoCodec, VideoFrame};
use crossbeam_channel::{Receiver, Sender, select};
use windows::Win32::Foundation::HANDLE;
use windows::Win32::Security::{
    DuplicateTokenEx, SecurityImpersonation, SetTokenInformation, TOKEN_ALL_ACCESS, TOKEN_DUPLICATE, TokenPrimary,
    TokenSessionId,
};
use windows::Win32::System::RemoteDesktop::WTSGetActiveConsoleSessionId;
use windows::Win32::System::Threading::{GetCurrentProcess, OpenProcessToken};

use crate::process::{self, ChildProcess, Environment};

/// `WTSGetActiveConsoleSessionId` returns this while no session is attached
/// to the console, for example during a session switch.
pub const NO_CONSOLE_SESSION: u32 = 0xFFFF_FFFF;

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

/// Hands encoded media from the frame ring to the transport of every client
/// of the session, so the clients of a shared session get the same stream,
/// design document 18. The sound layout goes to each client as an
/// AudioFormat control message in the transport's queue ahead of the
/// packets in that layout.
#[derive(Default)]
pub struct MediaSink {
    /// The media sender of each client with video, and whether it gets sound.
    senders: Mutex<HashMap<u32, (MediaSender, bool)>>,
    video_bytes: Mutex<HashMap<u32, u64>>,
    /// The encoded control message of the running capture's layout. The
    /// capture can start before a client's media, which then gets it when
    /// it attaches.
    audio_format: Mutex<Option<Vec<u8>>>,
}

impl MediaSink {
    pub fn attach(&self, client: u32, sender: MediaSender, audio: bool) {
        let mut senders = self.senders.lock().expect("media sender lock");
        if let Some(format) = self.audio_format.lock().expect("audio format lock").as_ref()
            && let Err(error) = sender.send(Channel::Control, format.clone())
        {
            tracing::debug!(%error, "sound layout not sent");
        }
        senders.insert(client, (sender, audio));
    }

    /// Turns sound on or off for a client whose media is attached.
    pub fn set_audio(&self, client: u32, audio: bool) {
        if let Some((_, sound)) = self.senders.lock().expect("media sender lock").get_mut(&client) {
            *sound = audio;
        }
    }

    /// A client left the session.
    pub fn detach(&self, client: u32) {
        self.senders.lock().expect("media sender lock").remove(&client);
    }

    /// The session ended, so its counters and the sound layout go too.
    pub fn clear(&self) {
        self.senders.lock().expect("media sender lock").clear();
        self.video_bytes.lock().expect("byte counter lock").clear();
        *self.audio_format.lock().expect("audio format lock") = None;
    }

    /// Video bytes of a display since the last call, for the actual bitrate.
    pub fn take_video_bytes(&self, display: u32) -> u64 {
        self.video_bytes.lock().expect("byte counter lock").remove(&display).unwrap_or(0)
    }

    /// Without an attached client media is dropped, and the host requests a
    /// keyframe when it attaches a client. A sound layout stays for clients
    /// that attach later.
    fn deliver(&self, record: FrameRecord) {
        let senders = self.senders.lock().expect("media sender lock");
        match record.kind {
            RecordKind::AudioFormat => self.audio_format_changed(&record.data, &senders),
            RecordKind::Video if !senders.is_empty() => {
                let display = u32::from(record.display);
                *self.video_bytes.lock().expect("byte counter lock").entry(display).or_default() +=
                    record.data.len() as u64;
                let codec = match Codec::try_from(i32::from(record.codec)) {
                    Ok(Codec::Hevc) => VideoCodec::Hevc,
                    Ok(Codec::Av1) => VideoCodec::Av1,
                    _ => VideoCodec::H264,
                };
                for (sender, _) in senders.values() {
                    let frame = VideoFrame { display, codec, capture_us: record.capture_us, data: record.data.clone() };
                    if let Err(error) = sender.write_video(frame) {
                        tracing::debug!(%error, "video dropped");
                    }
                }
            }
            RecordKind::Video => {}
            RecordKind::Audio => {
                for (sender, _) in senders.values().filter(|(_, audio)| *audio) {
                    let packet = AudioPacket { capture_us: record.capture_us, data: record.data.clone() };
                    if let Err(error) = sender.write_audio(packet) {
                        tracing::debug!(%error, "sound dropped");
                    }
                }
            }
        }
    }

    /// Keeps the capture's new layout for clients that attach later and
    /// sends it to the attached ones.
    fn audio_format_changed(&self, data: &[u8], senders: &HashMap<u32, (MediaSender, bool)>) {
        let format = match AudioFormat::decode(data) {
            Ok(format) => format,
            Err(error) => {
                tracing::warn!(%error, "the agent's sound layout does not decode");
                return;
            }
        };
        let message = ControlMessage { body: Some(Body::AudioFormat(format)) }.encode_to_vec();
        for (sender, _) in senders.values() {
            if let Err(error) = sender.send(Channel::Control, message.clone()) {
                tracing::debug!(%error, "sound layout not sent");
            }
        }
        *self.audio_format.lock().expect("audio format lock") = Some(message);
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

/// Starts arc-agent in the console session with a primary copy of the
/// service's SYSTEM token that carries the session ID.
fn spawn_agent(
    settings: &AgentSettings,
    session: u32,
    suffix: &str,
    command_pipe: &str,
    event_pipe: &str,
    vdd: Option<&VddDevice>,
) -> anyhow::Result<ChildProcess> {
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

    let mut arguments = vec![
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
    process::spawn(&token, "arc-agent.exe", &arguments, Environment::Service)
}
