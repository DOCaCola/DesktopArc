// SPDX-License-Identifier: MPL-2.0

//! The session thread, which owns the signaling connection and the
//! transport, design document 05.
//!
//! It sends the hello and the first offer with every data channel, answers
//! the host's renegotiation offers that add the video tracks, and turns
//! control, cursor, clipboard, and video messages into delegate calls and
//! video sink frames. Requests from the client arrive on a channel, so every
//! change to the session happens on this thread.
//!
//! When the connection drops after sign-in, the thread reconnects to the
//! same host key and signs in with the resume token, which the host accepts
//! for 60 seconds, then requests the display it streamed before.
//!
//! The microphone goes to the host while the user turned it on and the
//! client owns input, design document 13. A 10 ms tick drains it while it runs.
//!
//! File transfers run on a thread of their own, design document 16, whose
//! messages for the files channel this thread sends. Clipboard content with
//! copied files passes through that thread, which lists the files, and
//! comes back unless a newer clipboard change overtook it.
//!
//! Game controllers go to hosts that create virtual ones while the client
//! owns input, design document 11. A 100 ms tick repeats their states and
//! stops motors whose feedback ended.
//!
//! In a session shared with other clients, design document 18, pointer
//! moves of a client without input go to the others on the presence
//! channel, at most one per `PRESENCE_PERIOD`.

use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::{Duration, Instant};

use anyhow::Context;
use arc_audio::MultistreamLayout;
use arc_clipboard::{MIME_FILE_LIST, SyncAction};
use arc_identity::{DeviceKey, Fingerprint, PeerRole, SoftwareKey};
use arc_keymap::profile::{self as keymap, KeyAction};
use arc_proto::Message;
use arc_proto::channel::Channel;
use arc_proto::v1::control_message::Body;
use arc_proto::v1::sign_in::Method;
use arc_proto::v1::{
    AttendedRequest, BandwidthMode, ChromaFormat, ClientScreen, ClockProbe, Codec, CodecCapability, ConsoleSignIn,
    ControlMessage, CursorMessage, CursorPosition, DisplayMode, DisplayOffer, DisplayRequest, DisplayStatus, ErrorCode,
    FocusLockKeys, HostAccountCredentials, HostMonitor, HostStatistics, InputOwnership, LogRequest, MicrophoneState,
    PairedDeviceProof, ParticipantPointer, Platform, PresencePointer, RemoveAccess, Role, SecureAttention,
    SessionEndReason, SignIn, SignInFailure as ProtoSignInFailure, SignInMethod, StreamSettings, StreamedDisplay,
    VideoPause, cursor_message,
};
use arc_session::resume::RESUME_WINDOW;
use arc_session::signaling::{ByeReason, Signal, encode_device_key, sign_description, verify_description};
use arc_stats::{ClockSample, ClockSync};
use arc_transport::{CandidatePolicy, ReceivedVideo, Route, Transport, TransportConfig, TransportEvent, VideoCodec};
use crossbeam_channel::{Receiver, RecvTimeoutError, at, never, select, tick};

use crate::account::{AccountShared, SessionIce};
use crate::audio::{self, MicrophoneSender, SoundReceiver};
use crate::clipboard::{Clipboard, ClipboardDelivery, ClipboardOptions, ClipboardRequest, ClipboardTransferUpdate};
use crate::files::{Files, FilesOutput, FilesRequest, HostFileList, TransferDirection};
use crate::gamepad::{self, Gamepads};
use crate::input::{InputEncoder, InputEvent};
use crate::signaling::{self, Signaling};
use crate::video::{self, Frame};
use crate::{
    AccessRole, AudioSettings, Bandwidth, CaptureHint, ClientConfig, ClientScreenInfo, CodecPreference, ColorFormat,
    CursorImage, CursorPlacement, DecoderFormat, GamepadFeedback, GamepadInfo, GamepadInput, HostAudioEndpoint,
    HostIdentity, HostMicrophoneCable, HostMonitorInfo, HostPlatform, LockKeyState, MediaRelay, MediaRoute,
    ParticipantPlacement, QualityPreference, SessionDelegate, SessionEnd, SessionEndWarningReason, SessionParticipant,
    SessionState, SignInFailure, SignInOption, StreamStatistics, StreamedDisplayInfo, VideoCodecKind, VideoSettings,
    VirtualDisplayAbsence, VirtualDisplayOffer,
};

/// Start value of the bandwidth estimate. Clients send no media, so it only seeds str0m.
const INITIAL_BITRATE_KBPS: u32 = 5_000;

/// Least time between two keyframe requests for one display.
const KEYFRAME_RETRY: Duration = Duration::from_millis(500);

/// Time the bye gets to reach the host when the session ends.
const BYE_TIMEOUT: Duration = Duration::from_secs(1);

/// Waits between reconnection attempts. The last one repeats until the resume window ends.
const RECONNECT_DELAYS: [Duration; 4] =
    [Duration::from_secs(1), Duration::from_secs(2), Duration::from_secs(4), Duration::from_secs(5)];

/// How often the session encodes and sends what the microphone recorded.
const MICROPHONE_PERIOD: Duration = Duration::from_millis(10);

/// How often the session reports how far its clipboard data got to the host while it is on its way.
const CLIPBOARD_PROGRESS_PERIOD: Duration = Duration::from_millis(100);

/// Least time between two pointer positions for the other clients of a shared session.
const PRESENCE_PERIOD: Duration = Duration::from_millis(33);

/// How often the session measures the offset between its clock and the host's.
const CLOCK_PROBE_PERIOD: Duration = Duration::from_secs(1);

/// The host answers every clock probe, so while the connection works
/// something arrives from it at least once per `CLOCK_PROBE_PERIOD`. After
/// this long without anything from the host, the session tells the
/// delegate that the connection is interrupted.
const HOST_SILENCE: Duration = Duration::from_secs(2);

/// After this long without anything from the host, the session counts the
/// connection as lost and reconnects. ICE alone notices a lost path only
/// after about 20 seconds.
const HOST_LOST: Duration = Duration::from_secs(6);

/// Clock probes the session keeps. The one with the shortest round trip
/// gives the offset, and older probes drop out, so the offset follows the
/// drift between the two clocks.
const CLOCK_SAMPLES: usize = 16;

/// Marks errors after which the session can resume on a new connection.
#[derive(Debug, thiserror::Error)]
#[error("{0}")]
pub(crate) struct ConnectionLost(pub String);

/// Ends the session for a reason the app tells apart.
#[derive(Debug, thiserror::Error)]
#[error("{message}")]
pub(crate) struct SessionEnded {
    pub end: SessionEnd,
    pub message: String,
}

fn disconnected(message: &str) -> anyhow::Error {
    SessionEnded { end: SessionEnd::Disconnected, message: message.to_string() }.into()
}

/// Why the session ended, from the error that ended it.
fn session_end(error: &anyhow::Error) -> SessionEnd {
    match (error.downcast_ref::<SessionEnded>(), error.downcast_ref::<ConnectionLost>()) {
        (Some(ended), _) => ended.end.clone(),
        (None, Some(_)) => SessionEnd::ConnectionLost,
        (None, None) => SessionEnd::Failed,
    }
}

/// Why the session loop stopped.
enum Ending {
    /// The client or the host ended the session, or it failed in a way a new connection does not repair.
    Final(anyhow::Error),
    /// The connection to the host broke.
    Lost(anyhow::Error),
}

pub(crate) enum Request {
    SignInHostAccount {
        user_name: String,
        password: String,
        pair_device: bool,
    },
    SignInPairedDevice,
    SignInAttended {
        requester_name: String,
        control: bool,
    },
    Display(DisplayRequest),
    Input(InputEvent),
    KeyboardProfile(keymap::KeyboardProfile),
    KeyCombination(Vec<u16>),
    SecureAttention,
    FocusCapsLock(bool),
    ConsoleSignIn {
        user_name: String,
        password: String,
    },
    Keyframe(u32),
    VideoSettings(VideoSettings),
    AudioSettings(AudioSettings),
    Observe(bool),
    RemoveAccess,
    HostLog,
    /// A clipboard request, with the paths of the copied files the client read.
    Clipboard {
        request: ClipboardRequest,
        files: Vec<PathBuf>,
    },
    ClipboardOptions(ClipboardOptions),
    VideoPause {
        display: u32,
        paused: bool,
    },
    Microphone(bool),
    PointerLeft(u32),
    Files(FilesRequest),
    GamepadConnected(GamepadInfo),
    GamepadDisconnected(u32),
    Gamepad(GamepadInput),
    DropConnection,
    Disconnect,
}

/// The platform this client runs on, for its hello and its keyboard.
pub(crate) fn client_platform() -> keymap::Platform {
    if cfg!(target_os = "macos") { keymap::Platform::Mac } else { keymap::Platform::Windows }
}

/// How a session reaches its host.
pub(crate) enum SessionPath {
    /// The host's signaling listener at the configuration's address.
    Direct,
    /// Signals through the account's broker link to the account's host with this device ID.
    Broker { account: Arc<AccountShared>, host: String },
}

pub(crate) fn spawn(
    id: u64,
    config: ClientConfig,
    path: SessionPath,
    delegate: Arc<dyn SessionDelegate>,
    requests: Receiver<Request>,
) {
    std::thread::Builder::new()
        .name(format!("arc-client-{id}"))
        .spawn(move || {
            delegate.on_state(SessionState::Connecting);
            let end = match Worker::connect(id, &config, path, delegate.clone(), requests) {
                Ok(mut worker) => worker.run_until_closed(),
                Err(error) => error,
            };
            video::remove_sink(id);
            delegate.on_state(SessionState::Closed { end: session_end(&end), reason: format!("{end:#}") });
        })
        .expect("the session thread starts");
}

struct Worker {
    id: u64,
    delegate: Arc<dyn SessionDelegate>,
    requests: Receiver<Request>,
    key: SoftwareKey,
    config: ClientConfig,
    path: SessionPath,
    first_use: bool,
    // Declared before the runtime, so the signaling task's handles drop while the runtime still runs.
    signaling: Signaling,
    runtime: tokio::runtime::Runtime,
    transport: Transport,
    host_fingerprint: Fingerprint,
    host_name: String,
    host_platform: HostPlatform,
    sign_in_options: Vec<SignInOption>,
    challenge: Vec<u8>,
    account: String,
    /// The host's adapter addresses for Wake-on-LAN, from the last sign-in.
    host_mac_addresses: Vec<String>,
    role: AccessRole,
    /// Signs the session in again after a reconnect, from the last successful sign-in.
    resume_token: Option<String>,
    /// A reconnected session signs in with the resume token and requests its display again.
    resuming: bool,
    /// The displays the client asked for, which a resumed session requests
    /// again. The latest request may be a resize of the running virtual
    /// display, and its displays and sizes are the ones the window wants now.
    requested_display: Option<DisplayRequest>,
    /// Video track mid of each streamed display.
    display_mids: HashMap<u32, String>,
    /// Displays whose frames wait for a keyframe after loss or a new track.
    awaiting_keyframe: HashSet<u32>,
    keyframe_requested_at: HashMap<u32, Instant>,
    /// Fires when a display that still waits for a keyframe may ask again. A
    /// lost keyframe on a still screen is followed by no frame that would ask.
    keyframe_retry: Receiver<Instant>,
    input: InputEncoder,
    /// Turns physical keys into host keys, rebuilt when the host's hello names its platform.
    keyboard: keymap::Keyboard,
    /// The profile the client set, which replaces the default for the host's platform.
    chosen_profile: Option<keymap::KeyboardProfile>,
    /// The settings the host gets after every sign-in.
    stream_settings: StreamSettings,
    /// Displays the client paused, which the host gets again after every sign-in.
    paused_displays: HashSet<u32>,
    /// What reached the client per display since the host's last statistics.
    received: HashMap<u32, Received>,
    sound: SoundReceiver,
    clipboard: Clipboard,
    /// Counts the changes of the client's clipboard, so content whose files
    /// were still being listed never replaces a newer change.
    clipboard_change: u64,
    /// The user chose to watch the host without controlling it.
    observing: bool,
    /// The host's last input ownership answer. Input requests wait for it.
    owns_input: bool,
    /// The user turned the microphone on.
    microphone_on: bool,
    /// The microphone while the session sends it.
    microphone: Option<MicrophoneSender>,
    /// Ticks every `MICROPHONE_PERIOD` while the session sends the microphone.
    microphone_ticks: Receiver<Instant>,
    files: Files,
    /// Counts the connections to the host, as the file transfer thread does.
    connection: u64,
    /// The host's instance ID from its first hello, which changes when the host restarts.
    host_instance: Option<u64>,
    /// The host's hello offered pen input.
    host_pen_input: bool,
    /// The host's hello offered touch input.
    host_touch_input: bool,
    /// The host's hello offered virtual game controllers.
    host_gamepad_input: bool,
    /// The host's hello said that it picks codecs itself.
    host_chooses_codec: bool,
    /// The host's hello offered sign-in at its sign-in and lock screens.
    host_console_sign_in: bool,
    gamepads: Gamepads,
    /// Ticks every `gamepad::REPEAT_PERIOD` while `gamepad_ticking` is set.
    gamepad_ticks: Receiver<Instant>,
    gamepad_ticking: bool,
    clipboard_delivery: ClipboardDelivery,
    /// Ticks every `CLIPBOARD_PROGRESS_PERIOD` while `clipboard_ticking` is set.
    clipboard_ticks: Receiver<Instant>,
    clipboard_ticking: bool,
    /// The addresses the media flows between, from the transport.
    route: Option<Route>,
    /// The host's last participant list names other clients.
    shared: bool,
    /// When this client last sent its pointer to the other clients.
    presence_sent_at: Option<Instant>,
    /// A pointer position that waits for the presence period to pass.
    pending_presence: Option<PresencePointer>,
    /// Fires when the pending position may go.
    presence_due: Receiver<Instant>,
    /// Start of this client's clock, which counts microseconds from here for the clock sync.
    clock_start: Instant,
    /// Offset between this client's clock and the host's, which stamps frames with their capture time.
    clock: ClockSync,
    /// Ticks every `CLOCK_PROBE_PERIOD` while the control channel is open.
    clock_ticks: Receiver<Instant>,
    /// When anything last arrived from the host on this connection.
    heard_at: Instant,
    /// The delegate heard that nothing arrives from the host.
    host_silent: bool,
}

/// Frames, bytes, keyframe requests, and frame delays of one display since a point in time.
struct Received {
    since: Instant,
    frames: u32,
    bytes: u64,
    keyframe_requests: u32,
    /// Microseconds from capture on the host to arrival here, of the frames
    /// that arrived once the clock sync had an offset.
    arrival_delays_us: Vec<u32>,
}

impl Received {
    fn new() -> Received {
        Received { since: Instant::now(), frames: 0, bytes: 0, keyframe_requests: 0, arrival_delays_us: Vec::new() }
    }
}

impl Worker {
    /// Opens the first connection to the host.
    fn connect(
        id: u64,
        config: &ClientConfig,
        path: SessionPath,
        delegate: Arc<dyn SessionDelegate>,
        requests: Receiver<Request>,
    ) -> anyhow::Result<Worker> {
        let pinned = config
            .pinned_fingerprint
            .as_deref()
            .map(|hex| Fingerprint::from_hex(hex).context("the pinned fingerprint is no valid fingerprint"))
            .transpose()?;
        let key = crate::key::load_or_create(Path::new(&config.key_path))?;
        let runtime = tokio::runtime::Builder::new_multi_thread().worker_threads(1).enable_all().build()?;
        let (signaling, transport) = open_link(&runtime, config, &path, &key, pinned)?;

        // Until the host's hello arrives, keys pass through as if both ran the same platform.
        let client = client_platform();
        let host_platform = match client {
            keymap::Platform::Mac => HostPlatform::Mac,
            keymap::Platform::Windows => HostPlatform::Windows,
        };
        let files = Files::start(id, config.files.clone(), delegate.clone());
        Ok(Worker {
            id,
            delegate,
            requests,
            key,
            config: config.clone(),
            path,
            first_use: pinned.is_none(),
            host_fingerprint: Fingerprint::of(&signaling.host_key),
            signaling,
            runtime,
            transport,
            host_name: String::new(),
            host_platform,
            sign_in_options: Vec::new(),
            challenge: Vec::new(),
            account: String::new(),
            host_mac_addresses: Vec::new(),
            role: AccessRole::Viewer,
            resume_token: None,
            resuming: false,
            requested_display: None,
            display_mids: HashMap::new(),
            awaiting_keyframe: HashSet::new(),
            keyframe_requested_at: HashMap::new(),
            keyframe_retry: never(),
            input: InputEncoder::default(),
            keyboard: keymap::Keyboard::new(client, client),
            chosen_profile: None,
            stream_settings: StreamSettings::default(),
            paused_displays: HashSet::new(),
            received: HashMap::new(),
            sound: SoundReceiver::new(id, config.speakers)?,
            clipboard: Clipboard::new(config.clipboard.clone()),
            clipboard_change: 0,
            observing: config.start_observing,
            owns_input: false,
            microphone_on: false,
            microphone: None,
            microphone_ticks: never(),
            files,
            connection: 0,
            host_instance: None,
            host_pen_input: false,
            host_touch_input: false,
            host_gamepad_input: false,
            host_chooses_codec: false,
            host_console_sign_in: false,
            gamepads: Gamepads::default(),
            gamepad_ticks: never(),
            gamepad_ticking: false,
            clipboard_delivery: ClipboardDelivery::default(),
            clipboard_ticks: never(),
            clipboard_ticking: false,
            route: None,
            shared: false,
            presence_sent_at: None,
            pending_presence: None,
            presence_due: never(),
            clock_start: Instant::now(),
            clock: ClockSync::new(CLOCK_SAMPLES),
            clock_ticks: never(),
            heard_at: Instant::now(),
            host_silent: false,
        })
    }

    /// Runs the session across reconnects and returns the error that closed it.
    fn run_until_closed(&mut self) -> anyhow::Error {
        loop {
            let end = match self.run() {
                Ending::Lost(lost) if self.resume_token.is_some() => match self.reconnect(lost) {
                    Ok(()) => continue,
                    Err(end) => end,
                },
                Ending::Lost(end) | Ending::Final(end) => end,
            };
            self.say_goodbye(&end);
            return end;
        }
    }

    /// Runs until the session ends or the connection drops.
    fn run(&mut self) -> Ending {
        let requests = self.requests.clone();
        let signals = self.signaling.incoming.clone();
        let events = self.transport.events().clone();
        let file_messages = self.files.outgoing.clone();
        loop {
            let microphone_ticks = self.microphone_ticks.clone();
            let gamepad_ticks = self.gamepad_ticks.clone();
            let presence_due = self.presence_due.clone();
            let clock_ticks = self.clock_ticks.clone();
            let keyframe_retry = self.keyframe_retry.clone();
            let clipboard_ticks = self.clipboard_ticks.clone();
            let step = select! {
                recv(requests) -> request => match request {
                    Ok(request) => self.request(request),
                    Err(_) => Err(disconnected("the client released the session")),
                },
                recv(signals) -> signal => match signal {
                    Ok(signal) => self.signal(signal),
                    Err(_) => Err(ConnectionLost("the host closed the signaling connection".into()).into()),
                },
                recv(events) -> event => match event {
                    Ok(event) => self.transport_event(event),
                    Err(_) => Err(ConnectionLost("the transport stopped".into()).into()),
                },
                recv(microphone_ticks) -> _ => self.send_microphone(),
                recv(gamepad_ticks) -> now => self.gamepad_tick(now.expect("tick channels stay open")),
                recv(presence_due) -> now => self.send_pending_presence(now.expect("timer channels stay open")),
                recv(clock_ticks) -> _ => self.clock_tick(),
                recv(clipboard_ticks) -> _ => self.clipboard_tick(),
                recv(keyframe_retry) -> _ => {
                    self.retry_keyframes();
                    Ok(())
                }
                recv(file_messages) -> output => self.files_output(output.expect("the file transfer thread runs while the session does")),
            };
            match step {
                Ok(()) => {}
                Err(lost) if lost.downcast_ref::<ConnectionLost>().is_some() => return Ending::Lost(lost),
                Err(end) => return Ending::Final(end),
            }
        }
    }

    /// Opens new connections to the same host key until one works, within
    /// the resume window. Returns the reason the session ends when none does.
    fn reconnect(&mut self, lost: anyhow::Error) -> Result<(), anyhow::Error> {
        let reason = format!("{lost:#}");
        let ended = self.clipboard.connection_lost();
        self.clipboard_actions(ended)?;
        if let Some(sequence) = self.clipboard_delivery.connection_lost() {
            self.delegate.on_clipboard_transfer(
                TransferDirection::ToHost,
                sequence,
                ClipboardTransferUpdate::Cancelled,
            );
        }
        self.update_clipboard_ticks();
        // Input, the microphone, and file transfers wait for the resumed session's ownership answer.
        self.owns_input = false;
        // Clock probes wait for the new connection's control channel. The
        // offset to the host's clock is measured again, because this Mac's
        // clock stops while it sleeps.
        self.clock_ticks = never();
        self.clock = ClockSync::new(CLOCK_SAMPLES);
        // The Reconnecting state replaces the interruption.
        self.host_silent = false;
        self.update_microphone()?;
        self.update_gamepads()?;
        self.connection += 1;
        self.files.connection_lost();
        let deadline = Instant::now() + RESUME_WINDOW;
        let mut delays = RECONNECT_DELAYS.iter().copied().chain(std::iter::repeat(RECONNECT_DELAYS[3]));
        for attempt in 1.. {
            self.delegate.on_state(SessionState::Reconnecting { attempt, reason: reason.clone() });
            match open_link(&self.runtime, &self.config, &self.path, &self.key, Some(self.host_fingerprint)) {
                Ok((signaling, transport)) => {
                    self.signaling = signaling;
                    self.transport = transport;
                    self.display_mids.clear();
                    self.awaiting_keyframe.clear();
                    self.keyframe_requested_at.clear();
                    self.received.clear();
                    self.input = InputEncoder::default();
                    self.keyboard.release_all();
                    self.resuming = true;
                    return Ok(());
                }
                Err(error) => tracing::info!(attempt, error = format!("{error:#}"), "reconnecting failed"),
            }
            let delay = delays.next().expect("the delays repeat");
            if Instant::now() + delay >= deadline {
                break;
            }
            self.wait_offline(delay)?;
        }
        let message = format!("the connection to the host was lost and did not come back: {reason}");
        Err(SessionEnded { end: SessionEnd::ConnectionLost, message }.into())
    }

    /// Waits between reconnection attempts. Input has no host to go to, a
    /// display request, a profile, or a clipboard change applies to the
    /// resumed session, and a disconnect ends the session.
    fn wait_offline(&mut self, delay: Duration) -> anyhow::Result<()> {
        let until = Instant::now() + delay;
        loop {
            match self.requests.recv_deadline(until) {
                Ok(Request::Disconnect) => return Err(disconnected("the client disconnected")),
                Ok(Request::Display(request)) => self.requested_display = Some(request),
                Ok(Request::KeyboardProfile(profile)) => {
                    self.keyboard.set_profile(profile.clone());
                    self.chosen_profile = Some(profile);
                }
                Ok(Request::VideoSettings(settings)) => apply_video_settings(&mut self.stream_settings, settings),
                Ok(Request::AudioSettings(settings)) => {
                    apply_audio_settings(&mut self.stream_settings, &settings);
                    self.sound.set_playout(settings.sync_delay_ms, settings.low_latency);
                }
                Ok(Request::Clipboard { request, files }) => self.clipboard_request(request, files)?,
                Ok(Request::ClipboardOptions(options)) => self.clipboard.set_options(options),
                Ok(Request::VideoPause { display, paused }) => mark_paused(&mut self.paused_displays, display, paused),
                Ok(Request::Observe(observing)) => self.observing = observing,
                Ok(Request::Microphone(on)) => self.microphone_on = on,
                Ok(Request::Files(request)) => self.files.request(request),
                Ok(Request::RemoveAccess) => {
                    self.delegate.on_error("the access can only be removed while the host is connected".into())
                }
                Ok(Request::HostLog) => {
                    self.delegate.on_error("the host's log can only be read while the host is connected".into())
                }
                Ok(_) => {}
                Err(RecvTimeoutError::Timeout) => return Ok(()),
                Err(RecvTimeoutError::Disconnected) => return Err(disconnected("the client released the session")),
            }
        }
    }

    /// Tells the host why the session ends and waits briefly until the bye is out.
    fn say_goodbye(&mut self, end: &anyhow::Error) {
        let reason = match session_end(end) {
            SessionEnd::Disconnected => ByeReason::Ended,
            SessionEnd::ConnectionLost => ByeReason::ConnectionLost,
            _ => ByeReason::Error,
        };
        if self.signaling.send(Signal::Bye { reason, message: format!("{end:#}") }).is_ok() {
            let task = &mut self.signaling.task;
            let _ = self.runtime.block_on(async { tokio::time::timeout(BYE_TIMEOUT, task).await });
        }
    }

    fn request(&mut self, request: Request) -> anyhow::Result<()> {
        match request {
            Request::SignInHostAccount { user_name, password, pair_device } => {
                let credentials = HostAccountCredentials { user_name, password, pair_device };
                self.send_control(Body::SignIn(SignIn { method: Some(Method::HostAccount(credentials)) }))?;
            }
            Request::SignInPairedDevice => {
                let signature = arc_identity::sign_challenge(&self.key, &self.host_fingerprint, &self.challenge)?;
                let proof = PairedDeviceProof { signature };
                self.send_control(Body::SignIn(SignIn { method: Some(Method::PairedDevice(proof)) }))?;
            }
            Request::SignInAttended { requester_name, control } => {
                let request = AttendedRequest { requester_name, control };
                self.send_control(Body::SignIn(SignIn { method: Some(Method::Attended(request)) }))?;
                self.delegate.on_state(SessionState::AwaitingApproval);
            }
            Request::Display(request) => {
                self.send_control(Body::DisplayRequest(request.clone()))?;
                self.requested_display = Some(request);
            }
            Request::Input(InputEvent::Pointer { display, x, y }) if !self.owns_input => {
                self.share_pointer(PresencePointer { display, x: x.into(), y: y.into(), visible: true })?
            }
            Request::PointerLeft(display) if !self.owns_input => {
                self.share_pointer(PresencePointer { display, x: 0, y: 0, visible: false })?
            }
            Request::PointerLeft(_) => {}
            // Keys and clicks of a client that does not own input stay on the client.
            Request::Input(_) | Request::KeyCombination(_) | Request::SecureAttention | Request::FocusCapsLock(_)
                if !self.owns_input => {}
            Request::Input(InputEvent::Key { usage, down }) => {
                let actions = self.keyboard.key(usage, down);
                self.send_key_actions(actions)?;
            }
            Request::Input(event @ InputEvent::Button { down: true, .. }) => {
                let actions = self.keyboard.button_down();
                self.send_key_actions(actions)?;
                self.send_input(event)?;
            }
            Request::Input(InputEvent::ReleaseAll) => {
                self.keyboard.release_all();
                self.send_input(InputEvent::ReleaseAll)?;
            }
            Request::Input(event) => self.send_input(event)?,
            Request::KeyboardProfile(profile) => {
                self.keyboard.set_profile(profile.clone());
                self.chosen_profile = Some(profile);
            }
            Request::KeyCombination(usages) => {
                let actions = self.keyboard.combination(&usages);
                self.send_key_actions(actions)?;
            }
            Request::SecureAttention => self.send_control(Body::SecureAttention(SecureAttention {}))?,
            Request::ConsoleSignIn { user_name, password } => {
                self.send_control(Body::ConsoleSignIn(ConsoleSignIn { user_name, password }))?
            }
            Request::FocusCapsLock(caps_lock) => self.send_control(Body::FocusLockKeys(FocusLockKeys { caps_lock }))?,
            Request::Keyframe(display) => {
                self.awaiting_keyframe.insert(display);
                self.keyframe_requested_at.remove(&display);
                self.ask_for_keyframe(display);
            }
            Request::VideoSettings(settings) => {
                apply_video_settings(&mut self.stream_settings, settings);
                if self.resume_token.is_some() {
                    self.send_control(Body::StreamSettings(self.stream_settings.clone()))?;
                }
            }
            Request::AudioSettings(settings) => {
                apply_audio_settings(&mut self.stream_settings, &settings);
                self.sound.set_playout(settings.sync_delay_ms, settings.low_latency);
                if self.resume_token.is_some() {
                    self.send_control(Body::StreamSettings(self.stream_settings.clone()))?;
                }
            }
            Request::Clipboard { request, files } => self.clipboard_request(request, files)?,
            Request::ClipboardOptions(options) => self.clipboard.set_options(options),
            Request::VideoPause { display, paused } => {
                mark_paused(&mut self.paused_displays, display, paused);
                // The host answers a resume with a keyframe, and frames before it are dropped. The
                // resume counts as a request, so a lost keyframe is asked for again.
                if !paused {
                    self.awaiting_keyframe.insert(display);
                    self.keyframe_requested_at.insert(display, Instant::now());
                }
                self.schedule_keyframe_retry();
                if self.resume_token.is_some() {
                    self.send_control(Body::VideoPause(VideoPause { display, paused }))?;
                }
            }
            Request::Observe(observing) => {
                self.observing = observing;
                if self.resume_token.is_some() {
                    self.send_control(Body::InputOwnership(InputOwnership { owns_input: !observing }))?;
                }
            }
            Request::Microphone(on) => {
                self.microphone_on = on;
                self.update_microphone()?;
            }
            Request::Files(request) => self.files.request(request),
            Request::GamepadConnected(info) => {
                let outgoing = self.gamepads.connected(info);
                self.send_gamepad_messages(outgoing)?;
            }
            Request::GamepadDisconnected(index) => {
                let (outgoing, stopped) = self.gamepads.disconnected(index);
                stopped.into_iter().for_each(|feedback| self.delegate.on_gamepad_feedback(feedback));
                self.send_gamepad_messages(outgoing)?;
            }
            Request::Gamepad(input) => {
                let outgoing = self.gamepads.input(input);
                self.send_gamepad_messages(outgoing)?;
            }
            Request::RemoveAccess => self.send_control(Body::RemoveAccess(RemoveAccess {}))?,
            Request::HostLog => self.send_control(Body::LogRequest(LogRequest {}))?,
            Request::Disconnect => return Err(disconnected("the client disconnected")),
            Request::DropConnection => {
                return Err(ConnectionLost("the client dropped the connection to test reconnecting".into()).into());
            }
        }
        Ok(())
    }

    fn send_input(&mut self, event: InputEvent) -> anyhow::Result<()> {
        let (channel, records) = self.input.encode(event);
        self.transport.send(channel, records).map_err(|error| ConnectionLost(error.to_string()))?;
        Ok(())
    }

    fn send_key_actions(&mut self, actions: Vec<KeyAction>) -> anyhow::Result<()> {
        for action in actions {
            match action {
                KeyAction::Down(usage) => self.send_input(InputEvent::Key { usage, down: true })?,
                KeyAction::Up(usage) => self.send_input(InputEvent::Key { usage, down: false })?,
                KeyAction::SecureAttention => self.send_control(Body::SecureAttention(SecureAttention {}))?,
            }
        }
        Ok(())
    }

    /// Starts or stops sending the microphone. It runs while the user wants
    /// it and the client owns input, which a client that observes never does.
    /// The host learns when it starts and when the user turns it off. When
    /// the client loses input, the host stops it on its own.
    fn update_microphone(&mut self) -> anyhow::Result<()> {
        let sending = self.microphone_on && self.owns_input;
        if sending == self.microphone.is_some() {
            return Ok(());
        }
        if sending || !self.microphone_on {
            self.send_control(Body::Microphone(MicrophoneState { on: sending }))?;
        }
        if sending {
            self.microphone = Some(MicrophoneSender::start(self.id)?);
            self.microphone_ticks = tick(MICROPHONE_PERIOD);
        } else {
            self.microphone = None;
            self.microphone_ticks = never();
        }
        self.delegate.on_microphone_sending(sending);
        Ok(())
    }

    /// Encodes what the microphone recorded since the last tick and sends it.
    fn send_microphone(&mut self) -> anyhow::Result<()> {
        let microphone = self.microphone.as_mut().expect("the ticks run while the microphone does");
        let sender = self.transport.media_sender();
        for packet in microphone.drain()? {
            sender.write_audio(packet).map_err(|error| ConnectionLost(error.to_string()))?;
        }
        Ok(())
    }

    /// Passes the controllers to the host while it creates virtual ones and
    /// the session owns input. Losing input stops their motors.
    fn update_gamepads(&mut self) -> anyhow::Result<()> {
        let (outgoing, stopped) = self.gamepads.set_active(self.host_gamepad_input && self.owns_input);
        self.gamepad_feedback(stopped);
        self.send_gamepad_messages(outgoing)
    }

    fn gamepad_tick(&mut self, now: Instant) -> anyhow::Result<()> {
        let (outgoing, stopped) = self.gamepads.tick(now);
        self.gamepad_feedback(stopped);
        self.send_gamepad_messages(outgoing)
    }

    fn gamepad_feedback(&self, feedback: Vec<GamepadFeedback>) {
        for feedback in feedback {
            self.delegate.on_gamepad_feedback(feedback);
        }
    }

    /// Sends controller messages and starts or stops the repeat tick.
    fn send_gamepad_messages(&mut self, outgoing: Vec<gamepad::Outgoing>) -> anyhow::Result<()> {
        for message in outgoing {
            match message {
                gamepad::Outgoing::Control(body) => self.send_control(body)?,
                gamepad::Outgoing::Gamepad(data) => {
                    self.transport.send(Channel::Gamepad, data).map_err(|error| ConnectionLost(error.to_string()))?
                }
            }
        }
        self.update_gamepad_ticks();
        Ok(())
    }

    /// Starts or stops the repeat tick.
    fn update_gamepad_ticks(&mut self) {
        let ticking = self.gamepads.ticking();
        if ticking != self.gamepad_ticking {
            self.gamepad_ticking = ticking;
            self.gamepad_ticks = if ticking { tick(gamepad::REPEAT_PERIOD) } else { never() };
        }
    }

    /// Sends the pointer of a client without input to the other clients of
    /// a shared session. A position within the presence period of the last
    /// one waits for the period to pass, and a newer position replaces it.
    /// A pointer that leaves the video goes at once.
    fn share_pointer(&mut self, pointer: PresencePointer) -> anyhow::Result<()> {
        if !self.shared {
            return Ok(());
        }
        let now = Instant::now();
        match self.presence_sent_at {
            Some(sent) if pointer.visible && now < sent + PRESENCE_PERIOD => {
                if self.pending_presence.replace(pointer).is_none() {
                    self.presence_due = at(sent + PRESENCE_PERIOD);
                }
                Ok(())
            }
            _ => self.send_presence(pointer, now),
        }
    }

    fn send_pending_presence(&mut self, now: Instant) -> anyhow::Result<()> {
        let pointer = self.pending_presence.take().expect("the timer runs while a position waits");
        self.send_presence(pointer, now)
    }

    fn send_presence(&mut self, pointer: PresencePointer, now: Instant) -> anyhow::Result<()> {
        self.pending_presence = None;
        self.presence_due = never();
        self.presence_sent_at = Some(now);
        self.transport
            .send(Channel::Presence, pointer.encode_to_vec())
            .map_err(|error| ConnectionLost(error.to_string()).into())
    }

    /// Sends a message of the file transfer thread, unless it belongs to a
    /// lost connection, or applies clipboard content whose files it listed.
    fn files_output(&mut self, output: FilesOutput) -> anyhow::Result<()> {
        match output {
            FilesOutput::Message { connection, data } if connection == self.connection => {
                self.transport.send(Channel::Files, data).map_err(|error| ConnectionLost(error.to_string()).into())
            }
            FilesOutput::Message { .. } => Ok(()),
            FilesOutput::Listed { change, request } if request.is_local_change() && change != self.clipboard_change => {
                Ok(())
            }
            FilesOutput::Listed { request, .. } => {
                let actions = self.clipboard.request(request);
                self.clipboard_actions(actions)
            }
        }
    }

    /// Applies a clipboard request at once, or after the file transfer
    /// thread listed its files when the client copied any.
    fn clipboard_request(&mut self, request: ClipboardRequest, files: Vec<PathBuf>) -> anyhow::Result<()> {
        if request.is_local_change() {
            self.clipboard_change += 1;
        }
        if files.is_empty() {
            let actions = self.clipboard.request(request);
            return self.clipboard_actions(actions);
        }
        self.files.request(FilesRequest::ListClipboard { change: self.clipboard_change, request, files });
        Ok(())
    }

    fn signal(&mut self, signal: Signal) -> anyhow::Result<()> {
        match signal {
            Signal::Answer { sdp, signature } => {
                verify_description(&self.signaling.host_key, PeerRole::Host, &sdp, &signature)
                    .context("the host's answer")?;
                self.transport.accept_answer(sdp)?;
            }
            Signal::Offer { sdp, signature } => {
                verify_description(&self.signaling.host_key, PeerRole::Host, &sdp, &signature)
                    .context("the host's offer")?;
                let answer = self.transport.accept_offer(sdp)?;
                let signature = sign_description(&self.key, PeerRole::Client, &answer)?;
                self.signaling.send(Signal::Answer { sdp: answer, signature })?;
            }
            Signal::Candidate { candidate } => self.transport.add_remote_candidate(candidate)?,
            Signal::Bye { reason, message } => {
                let end = match reason {
                    ByeReason::Ended => SessionEnd::EndedByHost,
                    ByeReason::Busy => SessionEnd::HostBusy,
                    ByeReason::Replaced => SessionEnd::Replaced,
                    ByeReason::Shutdown => SessionEnd::HostShutdown,
                    // The host lost its side of the connection, which a new connection repairs.
                    ByeReason::ConnectionLost => {
                        return Err(ConnectionLost(format!("the host lost the connection: {message}")).into());
                    }
                    ByeReason::ClientOutdated => SessionEnd::ClientOutdated,
                    ByeReason::HostOutdated => SessionEnd::HostOutdated,
                    ByeReason::AccessRemoved => SessionEnd::AccessRemoved,
                    ByeReason::IdleTimeout => SessionEnd::IdleTimeout,
                    ByeReason::TimeLimit => SessionEnd::TimeLimit,
                    ByeReason::Error => SessionEnd::Failed,
                };
                return Err(SessionEnded { end, message: format!("the host ended the session: {message}") }.into());
            }
            Signal::Hello { .. } => tracing::warn!("the host sent a hello during the session"),
        }
        Ok(())
    }

    fn transport_event(&mut self, event: TransportEvent) -> anyhow::Result<()> {
        if matches!(event, TransportEvent::ChannelData(..) | TransportEvent::Video(_) | TransportEvent::Audio(_)) {
            self.heard_from_host();
        }
        match event {
            TransportEvent::Connected => tracing::info!("peer connection established"),
            TransportEvent::Disconnected => {
                return Err(ConnectionLost("the connection to the host was lost".into()).into());
            }
            TransportEvent::ChannelOpen(Channel::Control) => {
                self.heard_at = Instant::now();
                self.send_hello()?;
                self.send_clock_probe()?;
                self.clock_ticks = tick(CLOCK_PROBE_PERIOD);
            }
            TransportEvent::ChannelOpen(channel) => tracing::debug!(channel = channel.label(), "data channel open"),
            TransportEvent::ChannelClosed(channel) => tracing::debug!(channel = channel.label(), "data channel closed"),
            TransportEvent::ChannelData(channel, data) => self.channel_data(channel, &data)?,
            TransportEvent::Video(video) => self.video(video),
            TransportEvent::Audio(audio) => self.sound.receive(audio.contiguous, &audio.data),
            TransportEvent::Path(path) => self.route = path.route,
            TransportEvent::Closed => return Err(ConnectionLost("the connection closed".into()).into()),
            TransportEvent::LocalCandidate(candidate) if self.signaling.trickle => {
                self.signaling.send(Signal::Candidate { candidate })?
            }
            // Hosts send these events, which concern outgoing media.
            TransportEvent::KeyframeRequest { .. }
            | TransportEvent::BitrateEstimate { .. }
            | TransportEvent::CaptureAdmission { .. }
            // Direct-mode sessions offer their host candidates in the offer and trickle none.
            | TransportEvent::LocalCandidate(_) => {}
        }
        Ok(())
    }

    fn send_hello(&self) -> anyhow::Result<()> {
        let codecs = offered_decoders(&self.config).into_iter().map(codec_capability).collect();
        let platform = if cfg!(target_os = "macos") { Platform::Macos } else { Platform::Windows };
        self.send_control(Body::Hello(arc_proto::v1::Hello {
            protocol_major: arc_proto::PROTOCOL_MAJOR,
            protocol_minor: arc_proto::PROTOCOL_MINOR,
            platform: platform as i32,
            device_name: self.config.device_name.clone(),
            app_version: arc_build_info::VERSION.into(),
            screens: self.config.screens.iter().map(client_screen).collect(),
            codecs,
            audio_channels: audio::speaker_channels(self.config.speakers) as u32,
            preferred_codec: preferred_codec(self.config.codec) as i32,
            ..Default::default()
        }))
    }

    fn send_control(&self, body: Body) -> anyhow::Result<()> {
        let message = ControlMessage { body: Some(body) };
        self.transport
            .send(Channel::Control, message.encode_to_vec())
            .map_err(|error| ConnectionLost(error.to_string()))?;
        Ok(())
    }

    /// Asks for the host's clock, which turns frame capture times into delays, design document 04.
    fn send_clock_probe(&self) -> anyhow::Result<()> {
        self.send_control(Body::ClockProbe(ClockProbe { client_send_us: self.client_us(), ..Default::default() }))
    }

    /// Checks how long the host has been silent and sends the next clock
    /// probe, whose answer counts as hearing from the host.
    fn clock_tick(&mut self) -> anyhow::Result<()> {
        let silence = self.heard_at.elapsed();
        if silence >= HOST_LOST {
            return Err(
                ConnectionLost(format!("nothing arrived from the host for {} seconds", silence.as_secs())).into()
            );
        }
        if silence >= HOST_SILENCE && !self.host_silent {
            tracing::info!(silence_ms = silence.as_millis() as u64, "nothing arrives from the host");
            self.host_silent = true;
            self.delegate.on_connection_interrupted(true);
        }
        self.send_clock_probe()
    }

    fn heard_from_host(&mut self) {
        self.heard_at = Instant::now();
        if self.host_silent {
            tracing::info!("the host is heard again");
            self.host_silent = false;
            self.delegate.on_connection_interrupted(false);
        }
    }

    /// Microseconds on this client's clock.
    fn client_us(&self) -> u64 {
        self.clock_start.elapsed().as_micros() as u64
    }

    /// Carries out what the clipboard sync asks for, on the clipboard channel or at the delegate.
    /// A list of the host's files reaches the delegate decoded.
    fn clipboard_actions(&mut self, actions: Vec<SyncAction>) -> anyhow::Result<()> {
        for action in actions {
            match action {
                SyncAction::Send(message) => {
                    let data = message.encode_to_vec();
                    self.clipboard_delivery.handed(&message, data.len());
                    self.transport.send(Channel::Clipboard, data).map_err(|error| ConnectionLost(error.to_string()))?
                }
                SyncAction::PlaceDelayed { sequence, mimes, sensitive } => {
                    self.delegate.on_clipboard_offer(sequence, mimes, sensitive)
                }
                SyncAction::FormatReady { sequence, mime, data } if mime == MIME_FILE_LIST => {
                    match HostFileList::decode(&data) {
                        Ok(files) => self.delegate.on_clipboard_files(sequence, files),
                        Err(error) => {
                            tracing::warn!(%error, "the host's file list does not decode");
                            self.delegate.on_clipboard_cancelled(sequence);
                        }
                    }
                }
                SyncAction::FormatReady { sequence, mime, data } => {
                    self.delegate.on_clipboard_data(sequence, mime, data)
                }
                SyncAction::Receiving { sequence, mimes, bytes, total_bytes } => self.delegate.on_clipboard_transfer(
                    TransferDirection::FromHost,
                    sequence,
                    ClipboardTransferUpdate::Progress { mimes, bytes, total_bytes },
                ),
                SyncAction::TransferFinished { sequence } => self.delegate.on_clipboard_transfer(
                    TransferDirection::FromHost,
                    sequence,
                    ClipboardTransferUpdate::Finished,
                ),
                SyncAction::TransferCancelled { sequence } => {
                    self.delegate.on_clipboard_cancelled(sequence);
                    self.delegate.on_clipboard_transfer(
                        TransferDirection::FromHost,
                        sequence,
                        ClipboardTransferUpdate::Cancelled,
                    );
                }
                SyncAction::ReadLocal { sequence, mimes } => self.delegate.on_clipboard_read(sequence, mimes),
            }
        }
        self.update_clipboard_ticks();
        Ok(())
    }

    /// Reports how far the client's clipboard data got to the host.
    fn clipboard_tick(&mut self) -> anyhow::Result<()> {
        let backlog =
            self.transport.channel_backlog(Channel::Clipboard).map_err(|error| ConnectionLost(error.to_string()))?;
        for (sequence, update) in self.clipboard_delivery.progress(backlog) {
            self.delegate.on_clipboard_transfer(TransferDirection::ToHost, sequence, update);
        }
        self.update_clipboard_ticks();
        Ok(())
    }

    /// Starts or stops the progress tick of the client's clipboard data.
    fn update_clipboard_ticks(&mut self) {
        let ticking = self.clipboard_delivery.is_running();
        if ticking != self.clipboard_ticking {
            self.clipboard_ticking = ticking;
            self.clipboard_ticks = if ticking { tick(CLIPBOARD_PROGRESS_PERIOD) } else { never() };
        }
    }

    fn channel_data(&mut self, channel: Channel, data: &[u8]) -> anyhow::Result<()> {
        match channel {
            Channel::Control => {
                let message =
                    ControlMessage::decode(data).context("a control message from the host does not decode")?;
                if let Some(body) = message.body {
                    self.control(body)?;
                }
            }
            Channel::Cursor => {
                let message = CursorMessage::decode(data).context("a cursor message from the host does not decode")?;
                match message.body {
                    Some(cursor_message::Body::Shape(shape)) => self.delegate.on_cursor_image(CursorImage {
                        hash: shape.hash,
                        width: shape.width,
                        height: shape.height,
                        hotspot_x: shape.hotspot_x,
                        hotspot_y: shape.hotspot_y,
                        argb: shape.argb,
                        inversion_mask: shape.inversion_mask,
                        scale_percent: shape.scale_percent,
                    }),
                    Some(cursor_message::Body::ShapeHash(hash)) => self.delegate.on_cursor_cached(hash),
                    None => {}
                }
            }
            Channel::CursorPos => {
                let position =
                    CursorPosition::decode(data).context("a cursor position from the host does not decode")?;
                self.delegate.on_cursor_position(CursorPlacement {
                    display: position.display,
                    x: position.x,
                    y: position.y,
                    visible: position.visible && !position.suppressed,
                });
            }
            Channel::Clipboard => {
                let actions = self.clipboard.host_message(data)?;
                self.clipboard_actions(actions)?;
            }
            Channel::Files => self.files.host_message(data),
            Channel::Gamepad => {
                let feedback =
                    self.gamepads.feedback(data, Instant::now()).context("controller feedback from the host")?;
                if let Some(feedback) = feedback {
                    self.delegate.on_gamepad_feedback(feedback);
                }
                self.update_gamepad_ticks();
            }
            Channel::Input | Channel::Pointer | Channel::Pen => {
                tracing::debug!(channel = channel.label(), "the host sent on a client channel")
            }
            Channel::Presence => {
                let pointer = ParticipantPointer::decode(data)
                    .context("a participant's pointer from the host does not decode")?;
                self.delegate.on_participant_pointer(ParticipantPlacement {
                    participant: pointer.participant,
                    display: pointer.display,
                    x: pointer.x,
                    y: pointer.y,
                    visible: pointer.visible,
                });
            }
        }
        Ok(())
    }

    fn control(&mut self, body: Body) -> anyhow::Result<()> {
        match body {
            Body::Hello(hello) => {
                if self.host_instance.is_some_and(|instance| instance != hello.instance_id) {
                    let message = "the host restarted, so the session cannot resume".to_string();
                    return Err(SessionEnded { end: SessionEnd::HostRestarted, message }.into());
                }
                tracing::info!(host = %hello.device_name, version = %hello.app_version, "host hello");
                self.host_instance = Some(hello.instance_id);
                self.host_name = hello.device_name;
                self.host_platform = match Platform::try_from(hello.platform) {
                    Ok(Platform::Macos) => HostPlatform::Mac,
                    _ => HostPlatform::Windows,
                };
                self.keyboard = keymap::Keyboard::new(client_platform(), self.host_platform.into());
                if let Some(profile) = &self.chosen_profile {
                    self.keyboard.set_profile(profile.clone());
                }
                self.sign_in_options = hello.sign_in_methods.into_iter().filter_map(sign_in_option).collect();
                self.host_pen_input = hello.pen_input;
                self.host_touch_input = hello.touch_input;
                self.host_gamepad_input = hello.gamepad_input;
                self.host_chooses_codec = hello.host_chooses_codec;
                self.host_console_sign_in = hello.console_sign_in;
            }
            Body::SignInChallenge(_) if self.resuming => {
                let token = self.resume_token.clone().expect("a resuming session has a resume token");
                self.send_control(Body::SignIn(SignIn { method: Some(Method::ResumeToken(token)) }))?;
            }
            Body::SignInChallenge(challenge) => {
                self.challenge = challenge.challenge;
                let host = HostIdentity {
                    name: self.host_name.clone(),
                    platform: self.host_platform,
                    fingerprint: self.host_fingerprint.to_hex(),
                    fingerprint_display: self.host_fingerprint.display_groups(),
                    short_id: self.host_fingerprint.short_id(),
                    first_use: self.first_use,
                };
                self.delegate.on_state(SessionState::AwaitingSignIn { host, options: self.sign_in_options.clone() });
            }
            // The display offer that follows a successful sign-in completes the signed-in state.
            Body::SignInResult(result) if result.success => {
                self.account = result.account_name;
                self.role = access_role(result.role);
                self.resume_token = Some(result.resume_token);
                self.host_mac_addresses = result.mac_addresses;
                self.send_control(Body::StreamSettings(self.stream_settings.clone()))?;
                let actions = self.clipboard.signed_in();
                self.clipboard_actions(actions)?;
                for &display in &self.paused_displays {
                    self.send_control(Body::VideoPause(VideoPause { display, paused: true }))?;
                }
                if self.observing {
                    self.send_control(Body::InputOwnership(InputOwnership { owns_input: false }))?;
                }
            }
            Body::SignInResult(result) if self.resuming => {
                let message = format!("the host did not resume the session: {}", result.message);
                return Err(SessionEnded { end: SessionEnd::ConnectionLost, message }.into());
            }
            Body::SignInResult(result) => {
                tracing::info!(failure = result.failure, message = %result.message, "the host refused the sign-in");
                self.delegate.on_state(SessionState::SignInFailed {
                    failure: sign_in_failure(result.failure),
                    message: result.message,
                    retry_after_seconds: result.retry_after_seconds,
                })
            }
            // The host stopped the displays' streams when the connection dropped, so
            // a resize of running displays would start nothing. The resumed session
            // asks for its displays at their latest sizes instead.
            Body::DisplayOffer(offer) => match self.requested_display.clone().filter(|_| self.resuming) {
                Some(request) => {
                    self.request(Request::Display(DisplayRequest { fit_running_modes: false, ..request }))?
                }
                None => {
                    self.resuming = false;
                    let virtual_display = virtual_display_offer(&offer);
                    let virtual_display_absence = virtual_display_absence(&offer);
                    self.delegate.on_state(SessionState::SignedIn {
                        account: self.account.clone(),
                        role: self.role,
                        monitors: offer.monitors.into_iter().map(monitor_info).collect(),
                        mac_addresses: self.host_mac_addresses.clone(),
                        virtual_display,
                        virtual_display_absence,
                        pen_input: self.host_pen_input,
                        touch_input: self.host_touch_input,
                        gamepad_input: self.host_gamepad_input,
                        host_chooses_codec: self.host_chooses_codec,
                        console_sign_in: self.host_console_sign_in,
                    });
                }
            },
            Body::DisplayStatus(status) => {
                self.resuming = false;
                self.display_status(status);
            }
            Body::LockKeys(keys) => self.delegate.on_lock_keys(LockKeyState {
                caps_lock: keys.caps_lock,
                num_lock: keys.num_lock,
                scroll_lock: keys.scroll_lock,
            }),
            // The host has no cable to play the microphone into, so sending it is no use.
            Body::Error(report) if report.code == ErrorCode::DeviceUnavailable as i32 => {
                self.microphone_on = false;
                self.update_microphone()?;
                self.delegate.on_microphone_unavailable(report.message);
            }
            Body::Error(report) => self.delegate.on_error(report.message),
            Body::InputOwnership(ownership) => {
                self.owns_input = ownership.owns_input;
                if !ownership.owns_input {
                    self.keyboard.release_all();
                }
                self.update_microphone()?;
                self.files.set_permitted(ownership.owns_input);
                self.update_gamepads()?;
                self.delegate.on_input_ownership(ownership.owns_input);
            }
            Body::Statistics(statistics) => self.statistics(statistics),
            Body::ClockReply(reply) => self.clock.add(ClockSample {
                client_send_us: reply.client_send_us,
                host_receive_us: reply.host_receive_us,
                host_send_us: reply.host_send_us,
                client_receive_us: self.client_us(),
            }),
            Body::Participants(list) => {
                self.shared = list.participants.len() > 1;
                let you = list.your_id;
                let participants = list
                    .participants
                    .into_iter()
                    .map(|participant| SessionParticipant {
                        id: participant.id,
                        name: participant.name,
                        device_name: participant.device_name,
                        role: access_role(participant.role),
                        owns_input: participant.owns_input,
                        is_you: participant.id == you,
                    })
                    .collect();
                self.delegate.on_participants(participants);
            }
            Body::CaptureHint(hint) => self.delegate.on_capture_hint(CaptureHint {
                capture: hint.capture,
                cursor_confined: hint.cursor_confined,
                cursor_hidden: hint.cursor_hidden,
                fullscreen_window: hint.fullscreen_window,
            }),
            Body::HostLog(tail) => {
                self.delegate.on_host_log(tail.name, tail.size, String::from_utf8_lossy(&tail.text).into_owned())
            }
            Body::SessionEndWarning(warning) => {
                let reason = match SessionEndReason::try_from(warning.reason) {
                    Ok(SessionEndReason::IdleTimeout) => SessionEndWarningReason::IdleTimeout,
                    Ok(SessionEndReason::TimeLimit) => SessionEndWarningReason::TimeLimit,
                    Ok(SessionEndReason::Unspecified) | Err(_) => {
                        tracing::warn!(reason = warning.reason, "session end warning without a known reason");
                        return Ok(());
                    }
                };
                self.delegate.on_session_end_warning(reason, warning.seconds_left, warning.withdrawn);
            }
            Body::GamepadStatus(status) => {
                if let Some(status) = self.gamepads.status(status) {
                    self.delegate.on_gamepad_status(
                        status.index,
                        status.attached,
                        gamepad::gamepad_kind(status.emulated),
                        status.message,
                    );
                }
            }
            Body::ConsoleSignInResult(result) => {
                self.delegate.on_console_sign_in_result(result.signed_in, result.message);
            }
            Body::AudioFormat(format) => {
                let layout = MultistreamLayout {
                    channels: u8::try_from(format.channels).context("too many sound channels")?,
                    streams: u8::try_from(format.streams).context("too many sound streams")?,
                    coupled_streams: u8::try_from(format.coupled_streams).context("too many coupled sound streams")?,
                    mapping: format.mapping,
                };
                self.sound.set_format(&layout)?;
            }
            Body::AudioEndpoints(list) => self.delegate.on_host_audio_endpoints(
                list.endpoints
                    .into_iter()
                    .map(|endpoint| HostAudioEndpoint {
                        id: endpoint.id,
                        name: endpoint.name,
                        is_default: endpoint.is_default,
                    })
                    .collect(),
                list.microphone_cable.map(|cable| HostMicrophoneCable {
                    render_name: cable.render_name,
                    capture_name: cable.capture_name,
                }),
            ),
            other => tracing::debug!(?other, "control message not handled"),
        }
        Ok(())
    }

    /// Maps the video tracks to displays. A display on a new track waits for a keyframe.
    fn display_status(&mut self, status: DisplayStatus) {
        let previous = std::mem::take(&mut self.display_mids);
        for streamed in &status.displays {
            if previous.get(&streamed.display) != Some(&streamed.mid) {
                self.awaiting_keyframe.insert(streamed.display);
            }
            self.display_mids.insert(streamed.display, streamed.mid.clone());
        }
        let displays = status.displays.into_iter().map(streamed_info).collect();
        let monitors = status.monitors.into_iter().map(monitor_info).collect();
        let virtual_displays = status.mode != DisplayMode::HostDisplays as i32;
        self.delegate.on_state(SessionState::Streaming { displays, monitors, virtual_displays, notice: status.notice });
    }

    /// Passes an access unit to the video sink. After loss, frames wait for
    /// the next keyframe, so the decoder never sees a broken reference chain.
    fn video(&mut self, video: ReceivedVideo) {
        let Some(display) = self.display_mids.iter().find_map(|(display, mid)| (*mid == video.mid).then_some(*display))
        else {
            return;
        };
        let host_now_us = self.clock.to_host_us(self.client_us());
        let received = self.received.entry(display).or_insert_with(Received::new);
        received.frames += 1;
        received.bytes += video.data.len() as u64;
        if let Some(host_now_us) = host_now_us {
            received.arrival_delays_us.push(arrival_delay_us(host_now_us, video.capture_us));
        }
        if video.keyframe {
            self.awaiting_keyframe.remove(&display);
        } else if !video.contiguous || self.awaiting_keyframe.contains(&display) {
            if !video.contiguous {
                tracing::debug!(mid = %video.mid, "frames lost, asking for a keyframe");
            }
            self.awaiting_keyframe.insert(display);
            self.ask_for_keyframe(display);
            return;
        }
        let codec = match video.codec {
            VideoCodec::H264 => Codec::H264,
            VideoCodec::Hevc => Codec::Hevc,
            VideoCodec::Av1 => Codec::Av1,
        };
        let frame = Frame {
            display,
            codec: codec as u32,
            keyframe: video.keyframe,
            capture_us: video.capture_us,
            data: &video.data,
        };
        video::deliver(self.id, frame);
    }

    /// Sends a PLI for the display's track, at most once per `KEYFRAME_RETRY`.
    fn ask_for_keyframe(&mut self, display: u32) {
        let now = Instant::now();
        if self.keyframe_requested_at.get(&display).is_some_and(|at| now.duration_since(*at) < KEYFRAME_RETRY) {
            return;
        }
        let Some(mid) = self.display_mids.get(&display) else {
            return;
        };
        self.keyframe_requested_at.insert(display, now);
        self.received.entry(display).or_insert_with(Received::new).keyframe_requests += 1;
        if let Err(error) = self.transport.request_keyframe(mid.clone()) {
            tracing::debug!(%error, %mid, "keyframe request not sent");
        }
        self.schedule_keyframe_retry();
    }

    /// Asks again for each keyframe that has not arrived within `KEYFRAME_RETRY`.
    fn retry_keyframes(&mut self) {
        let waiting: Vec<u32> = self.displays_awaiting_keyframe().collect();
        for display in waiting {
            self.ask_for_keyframe(display);
        }
        self.schedule_keyframe_retry();
    }

    /// Sets the retry timer to the earliest request that may be repeated.
    fn schedule_keyframe_retry(&mut self) {
        let earliest = self
            .displays_awaiting_keyframe()
            .filter_map(|display| self.keyframe_requested_at.get(&display))
            .min()
            .copied();
        self.keyframe_retry = earliest.map_or_else(never, |requested| at(requested + KEYFRAME_RETRY));
    }

    /// Displays that wait for a keyframe while the host sends their video on a track.
    fn displays_awaiting_keyframe(&self) -> impl Iterator<Item = u32> + '_ {
        self.awaiting_keyframe
            .iter()
            .copied()
            .filter(|display| !self.paused_displays.contains(display) && self.display_mids.contains_key(display))
    }

    /// Adds what reached the client since the previous report to the host's statistics.
    fn statistics(&mut self, host: HostStatistics) {
        let mut received = self.received.insert(host.display, Received::new()).unwrap_or_else(Received::new);
        let seconds = received.since.elapsed().as_secs_f32();
        let received_fps = if seconds > 0.0 { received.frames as f32 / seconds } else { 0.0 };
        let received_kbps = if seconds > 0.0 { (received.bytes as f32 * 8.0 / 1000.0 / seconds) as u32 } else { 0 };
        received.arrival_delays_us.sort_unstable();
        let delays = &received.arrival_delays_us;
        self.delegate.on_statistics(StreamStatistics {
            display: host.display,
            encoder: host.encoder_name,
            target_kbps: host.target_kbps,
            estimate_kbps: host.estimate_kbps,
            sent_kbps: host.actual_kbps,
            encoded_frames: host.frame_rate,
            encode_p50_us: host.encode_p50_us,
            encode_p95_us: host.encode_p95_us,
            received_fps,
            received_kbps,
            keyframe_requests: received.keyframe_requests,
            arrival_p50_us: delays.get(delays.len() / 2).copied().unwrap_or(0),
            arrival_max_us: delays.last().copied().unwrap_or(0),
            round_trip_us: host.round_trip_us,
            loss_fraction: host.loss_fraction,
            route: self.route.as_ref().map(|route| MediaRoute {
                local_address: route.local.to_string(),
                remote_address: route.remote.to_string(),
                protocol: route.protocol.clone(),
                relay: route
                    .relay
                    .as_ref()
                    .map(|relay| MediaRelay { server: relay.server.clone(), protocol: relay.protocol.to_string() }),
            }),
        });
    }
}

/// Microseconds from a frame's capture to `host_now_us`, both on the host's
/// clock. The capture time crossed the network as a 32-bit RTP timestamp at
/// 90 kHz, which wraps about every 13 hours, so the difference is taken in
/// that clock. The clock offset is off by up to half a round trip, which can
/// put a frame that arrived quickly slightly before its capture.
fn arrival_delay_us(host_now_us: u64, capture_us: u64) -> u32 {
    let now_ticks = (host_now_us * 9 / 100) as u32;
    let capture_ticks = (capture_us * 9 / 100) as u32;
    let ticks = now_ticks.wrapping_sub(capture_ticks) as i32;
    (i64::from(ticks.max(0)) * 100 / 9) as u32
}

/// Puts the client's video settings into the stream settings for the host.
fn apply_video_settings(stream: &mut StreamSettings, settings: VideoSettings) {
    let (mode, kbps) = match settings.bandwidth {
        Bandwidth::Automatic => (BandwidthMode::Automatic, 0),
        Bandwidth::AutomaticWithLimit { kbps } => (BandwidthMode::AutomaticWithLimit, kbps),
        Bandwidth::Fixed { kbps } => (BandwidthMode::Fixed, kbps),
    };
    stream.bandwidth_mode = mode as i32;
    stream.bandwidth_kbps = kbps;
    stream.quality = match settings.quality {
        QualityPreference::Balanced => arc_proto::v1::QualityPreference::Balanced,
        QualityPreference::Smoothness => arc_proto::v1::QualityPreference::Smoothness,
        QualityPreference::Sharpness => arc_proto::v1::QualityPreference::Sharpness,
    } as i32;
    stream.frame_rate_limit = settings.frame_rate_limit;
}

/// Puts the client's sound settings into the stream settings for the host.
/// An empty endpoint identifier selects the host's default output.
fn apply_audio_settings(stream: &mut StreamSettings, settings: &AudioSettings) {
    stream.audio_enabled = settings.enabled;
    stream.high_audio_quality = settings.high_quality;
    stream.audio_endpoint_id = settings.endpoint_id.clone().unwrap_or_default();
}

fn mark_paused(paused_displays: &mut HashSet<u32>, display: u32, paused: bool) {
    if paused {
        paused_displays.insert(display);
    } else {
        paused_displays.remove(&display);
    }
}

/// Opens the signaling connection and the transport, and sends the hello and
/// the first offer with every data channel. Brokered sessions trickle the
/// candidates that the transport finds after the offer.
fn open_link(
    runtime: &tokio::runtime::Runtime,
    config: &ClientConfig,
    path: &SessionPath,
    key: &SoftwareKey,
    pinned: Option<Fingerprint>,
) -> anyhow::Result<(Signaling, Transport)> {
    let (signaling, ice) = match path {
        SessionPath::Direct => {
            let signaling = runtime.block_on(signaling::connect(&config.host, config.port, pinned))?;
            let ice = SessionIce { servers: Vec::new(), policy: CandidatePolicy::All, proxy: None };
            (signaling, ice)
        }
        SessionPath::Broker { account, host } => runtime.block_on(account.open_session(host, pinned))?,
    };
    let transport = Transport::start(TransportConfig {
        ice_ports: 0..=0,
        initial_bitrate_kbps: INITIAL_BITRATE_KBPS,
        ice_servers: ice.servers,
        candidate_policy: ice.policy,
        proxy: ice.proxy,
        port_mapping: false,
    })?;
    signaling.send(Signal::Hello {
        device_key: encode_device_key(key.verifying_key()),
        device_name: config.device_name.clone(),
        protocol_major: arc_proto::PROTOCOL_MAJOR,
    })?;
    let offer = transport.create_channel_offer()?;
    let signature = sign_description(key, PeerRole::Client, &offer)?;
    signaling.send(Signal::Offer { sdp: offer, signature })?;
    Ok((signaling, transport))
}

fn sign_in_option(method: i32) -> Option<SignInOption> {
    match SignInMethod::try_from(method).ok()? {
        SignInMethod::HostAccount => Some(SignInOption::HostAccount),
        SignInMethod::PairedDevice => Some(SignInOption::PairedDevice),
        SignInMethod::AttendedApproval => Some(SignInOption::AttendedApproval),
        SignInMethod::Unspecified => None,
    }
}

fn access_role(role: i32) -> AccessRole {
    match Role::try_from(role) {
        Ok(Role::Owner) => AccessRole::Owner,
        Ok(Role::Controller) => AccessRole::Controller,
        _ => AccessRole::Viewer,
    }
}

fn sign_in_failure(failure: i32) -> SignInFailure {
    match ProtoSignInFailure::try_from(failure) {
        Ok(ProtoSignInFailure::WrongCredentials) => SignInFailure::WrongCredentials,
        Ok(ProtoSignInFailure::PasswordChangeRequired) => SignInFailure::PasswordChangeRequired,
        Ok(ProtoSignInFailure::EmptyPassword) => SignInFailure::EmptyPassword,
        Ok(ProtoSignInFailure::TooManyAttempts) => SignInFailure::TooManyAttempts,
        Ok(ProtoSignInFailure::MethodDisabled) => SignInFailure::MethodDisabled,
        Ok(ProtoSignInFailure::NotPaired) => SignInFailure::NotPaired,
        Ok(ProtoSignInFailure::ResumeExpired) => SignInFailure::ResumeExpired,
        Ok(ProtoSignInFailure::HostError) => SignInFailure::HostError,
        Ok(ProtoSignInFailure::ComputerInUse) => SignInFailure::ComputerInUse,
        Ok(ProtoSignInFailure::Declined) => SignInFailure::Declined,
        Ok(ProtoSignInFailure::NoOnePresent) => SignInFailure::NoOnePresent,
        Ok(ProtoSignInFailure::NotAnswered) => SignInFailure::NotAnswered,
        Ok(ProtoSignInFailure::Busy) => SignInFailure::Busy,
        Ok(ProtoSignInFailure::Unspecified) | Err(_) => SignInFailure::Unspecified,
    }
}

fn monitor_info(monitor: HostMonitor) -> HostMonitorInfo {
    HostMonitorInfo {
        index: monitor.index,
        name: monitor.friendly_name,
        width: monitor.width_px,
        height: monitor.height_px,
        refresh_mhz: monitor.refresh_mhz,
        scale_percent: monitor.scale_percent,
        x: monitor.x,
        y: monitor.y,
        primary: monitor.primary,
        is_virtual: monitor.is_virtual,
    }
}

fn client_screen(screen: &ClientScreenInfo) -> ClientScreen {
    ClientScreen {
        width_px: screen.width,
        height_px: screen.height,
        scale_percent: screen.scale_percent,
        refresh_mhz: screen.refresh_mhz,
        x: screen.x,
        y: screen.y,
        fullscreen_width_px: screen.fullscreen_width,
        fullscreen_height_px: screen.fullscreen_height,
        hdr_headroom_percent: screen.hdr_headroom_percent,
    }
}

/// The host offers virtual displays when it lists the virtual-only mode.
fn virtual_display_offer(offer: &DisplayOffer) -> Option<VirtualDisplayOffer> {
    let offered = offer.modes.contains(&(DisplayMode::VirtualDisplaysOnly as i32)) && offer.max_virtual_displays > 0;
    offered.then_some(VirtualDisplayOffer {
        max_displays: offer.max_virtual_displays,
        max_width: offer.max_virtual_width,
        max_height: offer.max_virtual_height,
        default_scale_percent: offer.default_scale_percent,
        keeps_after_disconnect: offer.keeps_virtual_displays,
    })
}

fn virtual_display_absence(offer: &DisplayOffer) -> Option<VirtualDisplayAbsence> {
    match offer.virtual_display_absence() {
        arc_proto::v1::VirtualDisplayAbsence::Unspecified => None,
        arc_proto::v1::VirtualDisplayAbsence::NotInstalled => Some(VirtualDisplayAbsence::NotInstalled),
        arc_proto::v1::VirtualDisplayAbsence::TurnedOff => Some(VirtualDisplayAbsence::TurnedOff),
        arc_proto::v1::VirtualDisplayAbsence::DriverFailed => Some(VirtualDisplayAbsence::DriverFailed),
    }
}

/// The decoders the hello offers, in the client's order of preference. The
/// chosen color format comes first and 4:2:0 8-bit follows it. Only formats
/// the client decodes are offered.
fn offered_decoders(config: &ClientConfig) -> Vec<DecoderFormat> {
    let codecs = [VideoCodecKind::Av1, VideoCodecKind::Hevc, VideoCodecKind::H264];
    let mut formats = vec![config.color_format];
    if config.color_format != ColorFormat::Yuv420Bit8 {
        formats.push(ColorFormat::Yuv420Bit8);
    }
    formats
        .into_iter()
        .flat_map(|format| codecs.iter().map(move |&codec| DecoderFormat { codec, format }))
        .filter(|decoder| config.decoders.contains(decoder))
        .collect()
}

fn preferred_codec(preference: CodecPreference) -> Codec {
    match preference {
        CodecPreference::Automatic => Codec::Unspecified,
        CodecPreference::H264 => Codec::H264,
        CodecPreference::Hevc => Codec::Hevc,
        CodecPreference::Av1 => Codec::Av1,
    }
}

fn codec_capability(decoder: DecoderFormat) -> CodecCapability {
    let codec = match decoder.codec {
        VideoCodecKind::H264 => Codec::H264,
        VideoCodecKind::Hevc => Codec::Hevc,
        VideoCodecKind::Av1 => Codec::Av1,
    };
    let (chroma, bit_depth) = match decoder.format {
        ColorFormat::Yuv420Bit8 => (ChromaFormat::ChromaFormat420, 8),
        ColorFormat::Yuv444Bit8 => (ChromaFormat::ChromaFormat444, 8),
        ColorFormat::Yuv420Bit10 => (ChromaFormat::ChromaFormat420, 10),
        ColorFormat::Yuv444Bit10 => (ChromaFormat::ChromaFormat444, 10),
    };
    CodecCapability { codec: codec as i32, chroma: chroma as i32, bit_depth, ..Default::default() }
}

fn streamed_info(streamed: StreamedDisplay) -> StreamedDisplayInfo {
    let codec = match Codec::try_from(streamed.codec) {
        Ok(Codec::Hevc) => VideoCodecKind::Hevc,
        Ok(Codec::Av1) => VideoCodecKind::Av1,
        _ => VideoCodecKind::H264,
    };
    let color_format = match (ChromaFormat::try_from(streamed.chroma), streamed.bit_depth) {
        (Ok(ChromaFormat::ChromaFormat444), 10) => ColorFormat::Yuv444Bit10,
        (Ok(ChromaFormat::ChromaFormat444), _) => ColorFormat::Yuv444Bit8,
        (_, 10) => ColorFormat::Yuv420Bit10,
        _ => ColorFormat::Yuv420Bit8,
    };
    StreamedDisplayInfo {
        display: streamed.display,
        monitor_index: streamed.monitor_index,
        codec,
        width: streamed.width_px,
        height: streamed.height_px,
        refresh_mhz: streamed.refresh_mhz,
        is_virtual: streamed.is_virtual,
        encoder: streamed.encoder_name,
        color_format,
        hdr: streamed.hdr,
        resolution_set_by_app: streamed.resolution_set_by_app,
        resolution_app_name: streamed.resolution_app_name,
    }
}
