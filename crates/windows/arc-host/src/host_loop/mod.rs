// SPDX-License-Identifier: MPL-2.0

//! The host loop, one thread that owns the session and the display state.
//!
//! It waits on new signaling connections, the agent supervisor, the
//! transport and the signaling connection of every client, and a one-second
//! ticker, so every change to the state happens on this thread. One session
//! runs at a time, and up to four clients share it, design document 18. The
//! first client that signed in decides the displays, every client gets the
//! same encoded stream, and one client owns input at a time. A new
//! connection from the device of a connected client replaces that client.

mod approval;
mod console_sign_in;
mod control;
mod display;
mod files;
mod gamepad;

use std::collections::{HashMap, HashSet, VecDeque};
use std::sync::Arc;
use std::time::{Duration, Instant};

use anyhow::anyhow;
use arc_display_vdd::device::VddDevice;
use arc_files::{FileTransfers, ReceivePolicy};
use arc_identity::{DeviceKey, Fingerprint, PeerRole, VerifyingKey};
use arc_proto::Message;
use arc_proto::channel::Channel;
use arc_proto::v1::agent_command::Body as Command;
use arc_proto::v1::control_message::Body;
use arc_proto::v1::user_command::Body as UserCommand;
use arc_proto::v1::{
    AgentReady, AudioEndpoints, CaptureHint, ControlMessage, CursorShape, DisplayMode, DisplayRequest, ErrorCode,
    ErrorReport, FileRefusal, HostMonitor, LockKeys, Participant, Participants, SessionEndReason, SessionEndWarning,
    StartAudio, StreamSettings, StreamStarted, StreamTarget, StreamedDisplay, VirtualDisplaySpec,
};
use arc_session::paired::PairedDeviceStore;
use arc_session::resume::{RESUME_WINDOW, ResumeTokens};
use arc_session::signaling::{ByeReason, Signal, decode_device_key, sign_description, verify_description};
use arc_session::signin::RateLimiter;
use arc_session::{HostInfo, HostSession, SessionState};
use arc_transport::{MediaOffer, PathStatistics, Transport, TransportConfig, TransportEvent};
use crossbeam_channel::{Receiver, Select, Sender};
use serde_json::json;
use tokio::sync::mpsc::UnboundedSender;

use self::approval::PendingApproval;
use crate::agent::{AgentCommands, AgentNotice, MediaSink};
use crate::audit::AuditLog;
use crate::auth::WindowsAuthenticator;
use crate::broker::BrokerHandle;
use crate::config::HostConfig;
use crate::connection::{IncomingConnection, Origin};
use crate::console::{ConsoleSignIn, Outcome};
use crate::displays;
use crate::gamepads::{Gamepads, Motors};
use crate::paths::Paths;
use crate::user_helper::{UserCommands, UserNotice};

/// Start value of the bandwidth estimate.
const INITIAL_BITRATE_KBPS: u32 = 5_000;

/// Displays one session streams at most, design document 01.
const MAX_DISPLAYS: u32 = 4;

/// Clients that share one session at most, design document 18.
const MAX_CLIENTS: usize = 4;

/// Virtual displays outlive a dropped or replaced connection by the resume
/// window, so a client that reconnects finds its displays as it left them.
const RESTORE_DELAY: Duration = RESUME_WINDOW;

/// Time the agent gets to restore the topology when the service stops.
const SHUTDOWN_RESTORE_TIMEOUT: Duration = Duration::from_secs(10);

/// The idle timeout and the time limit warn the client this long ahead.
const END_WARNING: Duration = Duration::from_secs(60);

/// The receivers the run loop waits on before those of the clients.
const HOST_SOURCES: usize = 8;

/// Numbers the clients of the host, and the participants of design document 18.
type ClientId = u32;

/// What happens after the agent restored the saved topology.
enum AfterRestore {
    Nothing,
    /// The session continues on host displays.
    HostDisplays(DisplayRequest),
    /// The session continues on new virtual displays, built from the
    /// physical topology that the restore brought back.
    VirtualDisplays(DisplayRequest),
}

/// Where the session's display request stands.
enum Flow {
    Idle,
    /// The agent saves the topology before VDD turns on.
    SavingTopology(Vec<VirtualDisplaySpec>, VddDevice),
    /// The agent waits for VDD's monitors and applies the virtual topology.
    ApplyingTopology,
    /// The agent reports the monitors after the topology was restored.
    ListingMonitors(DisplayRequest),
    /// The agent opens capture and encoders for every target.
    StartingStreams(Vec<StreamStarted>),
    /// The agent streams, and each client that asked for the displays
    /// negotiates its tracks.
    Streaming,
    /// The agent changes the running virtual displays' modes while the
    /// streams and their tracks keep running.
    ResizingDisplay,
}

impl Flow {
    /// A display change is under way, so a new request has to wait.
    fn busy(&self) -> bool {
        !matches!(self, Flow::Idle | Flow::Streaming)
    }

    /// The streamed displays and their tracks stay as they are, so clients
    /// can negotiate them.
    fn streams(&self) -> bool {
        matches!(self, Flow::Streaming | Flow::ResizingDisplay)
    }
}

/// One client's connection to the session.
struct Client {
    id: ClientId,
    host: HostSession,
    transport: Transport,
    signals_in: Receiver<Signal>,
    signals_out: UnboundedSender<Signal>,
    client_key: VerifyingKey,
    client_name: String,
    /// The person's name in the participant list, the account that signed
    /// in or the requester of an attended request.
    participant_name: String,
    origin: Origin,
    started: Instant,
    settings: StreamSettings,
    estimate_kbps: u32,
    /// The client asked for the displays.
    wants_video: bool,
    /// Video track mid of every display that has a track.
    mids: HashMap<u32, String>,
    audio_negotiated: bool,
    /// The offer that adds tracks, until the client answers it.
    offer: Option<MediaOffer>,
    /// The client's transport gets the stream.
    receiving: bool,
    /// Notice for the client's next display status.
    notice: String,
    /// Displays the client paused, for example while their window is hidden.
    client_paused: HashSet<u32>,
    /// The client's network queue stands.
    admission_paused: bool,
    /// The connection's latest round trip, loss, and route.
    path: PathStatistics,
    /// The agent plays the client's microphone into the cable.
    microphone: bool,
    /// The last keyboard, mouse, or controller input from the client, for the idle timeout.
    last_input: Instant,
    /// The end the client was last warned about.
    end_warning: Option<SessionEndReason>,
    /// Answers file offers the user helper does not get.
    file_refusals: FileTransfers,
    /// Hashes of the cursor shapes whose pixels went to the client, oldest
    /// first, as the client keeps them.
    cursor_shapes: VecDeque<u64>,
    /// The attended request the person at the console decides on.
    approval: Option<PendingApproval>,
}

impl Client {
    fn send(&self, body: Body) {
        let message = ControlMessage { body: Some(body) };
        if let Err(error) = self.transport.send(Channel::Control, message.encode_to_vec()) {
            tracing::debug!(%error, client = self.id, "control message not sent");
        }
    }

    fn send_files(&self, data: Vec<u8>) {
        if let Err(error) = self.transport.send(Channel::Files, data) {
            tracing::debug!(%error, client = self.id, "files channel message not sent");
        }
    }

    fn signed_in(&self) -> bool {
        self.host.state() == SessionState::SignedIn
    }

    fn fingerprint_hex(&self) -> String {
        self.host.client_fingerprint().to_hex()
    }

    /// Keyboard, mouse, or controller input came from the client, which
    /// restarts the idle timeout and withdraws its warning.
    fn input_arrived(&mut self) {
        self.last_input = Instant::now();
        if self.end_warning == Some(SessionEndReason::IdleTimeout) {
            self.end_warning = None;
            self.send(Body::SessionEndWarning(SessionEndWarning {
                reason: SessionEndReason::IdleTimeout as i32,
                seconds_left: 0,
                withdrawn: true,
            }));
        }
    }
}

/// What the clients of the session share.
struct Session {
    /// In the order they connected.
    clients: Vec<Client>,
    /// Encoder target of each display.
    display_kbps: u32,
    request: Option<DisplayRequest>,
    /// The latest window size that arrived while the displays changed.
    pending_fit: Option<DisplayRequest>,
    mode: DisplayMode,
    flow: Flow,
    targets: Vec<StreamTarget>,
    /// The displays the agent streams. Each client has its own track mids,
    /// so the mids here stay empty.
    streamed: Vec<StreamedDisplay>,
    /// The mode the host last applied to each virtual monitor, by device
    /// name. A virtual monitor that runs another mode runs an app's.
    applied_modes: HashMap<String, display::RunningMode>,
    /// Notice for the next display status.
    notice: String,
    statistics_at: HashMap<u32, Instant>,
    /// Transfers the user helper runs, as (host sends, transfer number).
    running_transfers: Vec<(bool, u64)>,
    /// The client the user helper's transfers belong to, the last one that owned input.
    files_client: Option<ClientId>,
    /// The sound capture the agent runs, `None` while sound is off.
    audio: Option<StartAudio>,
    /// The frame rate limit and the quality the agent encodes with.
    frame_rate_limit: u32,
    quality: i32,
}

impl Session {
    fn new() -> Session {
        Session {
            clients: Vec::new(),
            display_kbps: 0,
            request: None,
            pending_fit: None,
            mode: DisplayMode::Unspecified,
            flow: Flow::Idle,
            targets: Vec::new(),
            streamed: Vec::new(),
            applied_modes: HashMap::new(),
            notice: String::new(),
            statistics_at: HashMap::new(),
            running_transfers: Vec::new(),
            files_client: None,
            audio: None,
            frame_rate_limit: 0,
            quality: 0,
        }
    }

    fn client(&self, id: ClientId) -> Option<&Client> {
        self.clients.iter().find(|client| client.id == id)
    }

    fn client_mut(&mut self, id: ClientId) -> Option<&mut Client> {
        self.clients.iter_mut().find(|client| client.id == id)
    }

    /// The client for a control message or an approval answer, which may
    /// sign it in. It takes input at sign-in only while no other client is
    /// signed in, so every later client of a shared session starts without
    /// input, design document 18.
    fn client_for_sign_in(&mut self, id: ClientId) -> Option<&mut Client> {
        let others_signed_in = self.clients.iter().any(|client| client.id != id && client.signed_in());
        let client = self.client_mut(id)?;
        client.host.set_input_on_sign_in(!others_signed_in);
        Some(client)
    }

    fn signed_in_clients(&self) -> impl Iterator<Item = &Client> {
        self.clients.iter().filter(|client| client.signed_in())
    }

    /// The first client that signed in decides the displays and the
    /// encoder settings, design document 18. A resumed connection keeps
    /// the time of its first sign-in, so a lead whose network dropped
    /// decides again after it resumed.
    fn lead(&self) -> Option<&Client> {
        self.signed_in_clients().min_by_key(|client| client.host.signed_in_at())
    }

    /// The client that owns input.
    fn controller(&self) -> Option<&Client> {
        self.clients.iter().find(|client| client.host.may_control())
    }

    /// Sends a control message to every signed-in client.
    fn broadcast(&self, body: Body) {
        for client in self.signed_in_clients() {
            client.send(body.clone());
        }
    }
}

/// An error report for a client.
fn error_body(code: ErrorCode, message: impl Into<String>) -> Body {
    Body::Error(ErrorReport {
        code: code as i32,
        message: message.into(),
        update_side: String::new(),
        displays: Vec::new(),
    })
}

/// Which client owned input and whether a client was signed in, before its
/// session handled a message or an approval answer.
struct Standing {
    controller: Option<ClientId>,
    signed_in: bool,
}

pub struct HostLoop {
    paths: Paths,
    config: HostConfig,
    key: Arc<dyn DeviceKey>,
    host_fingerprint: Fingerprint,
    /// Random for each start of the service, so resuming clients notice a restart.
    instance_id: u64,
    device_name: String,
    agent: AgentCommands,
    media: Arc<MediaSink>,
    /// Commands for the arc-user helper, and whether one runs.
    user: UserCommands,
    /// Presence reports to the broker connection.
    broker: BrokerHandle,
    /// The console session of the running arc-user helper.
    user_session: Option<u32>,
    /// Numbers the attended requests.
    approval_requests: u64,
    agent_ready: Option<AgentReady>,
    agent_started_before: bool,
    monitors: Vec<HostMonitor>,
    /// The agent reports lock keys and capture hints when they change, so a
    /// client that signs in later gets the last report.
    lock_keys: Option<LockKeys>,
    capture_hint: Option<CaptureHint>,
    /// The agent's last list of render endpoints, for clients that sign in later.
    audio_endpoints: Option<AudioEndpoints>,
    /// The host's current cursor shape, for clients that sign in later.
    cursor_shape: Option<CursorShape>,
    /// The last input from this computer's own keyboard or mouse that the agent reported.
    last_local_input: Option<Instant>,
    authenticator: WindowsAuthenticator,
    paired: PairedDeviceStore,
    limiter: RateLimiter,
    resume: ResumeTokens,
    audit: AuditLog,
    session: Option<Session>,
    /// The ID of the next client that connects.
    next_client: ClientId,
    /// Set while the agent restores the saved topology.
    restoring: Option<AfterRestore>,
    /// Time of the restore after a session with virtual displays ended.
    restore_at: Option<Instant>,
    /// What VDD runs with while the service has it on.
    vdd: Option<displays::RunningVdd>,
    /// The connection to ViGEmBus once a client found it installed.
    gamepads: Option<Gamepads>,
    /// The motors games set on virtual controllers, from the driver's threads.
    motors_sender: Sender<Motors>,
    motors: Receiver<Motors>,
    /// Requests to the credential provider and their outcomes.
    console: ConsoleSignIn,
    console_outcomes: Receiver<Outcome>,
    /// The account of the running sign-in at the console.
    console_request: Option<String>,
}

/// The host loop's ways to the agent, the arc-user helper, the broker
/// connection, and the credential provider.
pub struct Channels {
    pub agent: AgentCommands,
    pub media: Arc<MediaSink>,
    pub user: UserCommands,
    pub broker: BrokerHandle,
    pub console: ConsoleSignIn,
    pub console_outcomes: Receiver<Outcome>,
}

impl HostLoop {
    pub fn new(
        paths: Paths,
        config: HostConfig,
        key: Arc<dyn DeviceKey>,
        device_name: String,
        channels: Channels,
    ) -> anyhow::Result<HostLoop> {
        let Channels { agent, media, user, broker, console, console_outcomes } = channels;
        let (motors_sender, motors) = crossbeam_channel::unbounded();
        Ok(HostLoop {
            paired: PairedDeviceStore::load(&paths.paired_devices)?,
            audit: AuditLog::open(&paths.audit_log)?,
            host_fingerprint: key.fingerprint(),
            instance_id: rand::random(),
            paths,
            config,
            key,
            device_name,
            agent,
            media,
            user,
            broker,
            user_session: None,
            approval_requests: 0,
            agent_ready: None,
            agent_started_before: false,
            monitors: Vec::new(),
            lock_keys: None,
            capture_hint: None,
            audio_endpoints: None,
            cursor_shape: None,
            last_local_input: None,
            authenticator: WindowsAuthenticator,
            limiter: RateLimiter::default(),
            resume: ResumeTokens::default(),
            session: None,
            next_client: 1,
            restoring: None,
            restore_at: None,
            vdd: None,
            gamepads: None,
            motors_sender,
            motors,
            console,
            console_outcomes,
            console_request: None,
        })
    }

    pub fn run(
        mut self,
        stop: &Receiver<()>,
        connections: &Receiver<IncomingConnection>,
        notices: &Receiver<AgentNotice>,
        user_notices: &Receiver<UserNotice>,
    ) {
        let ticker = crossbeam_channel::tick(Duration::from_secs(1));
        let motors = self.motors.clone();
        let console_outcomes = self.console_outcomes.clone();
        loop {
            // The handlers change the clients, so the loop waits on copies of their receivers.
            let clients: Vec<(ClientId, Receiver<TransportEvent>, Receiver<Signal>)> = self
                .session
                .iter()
                .flat_map(|session| &session.clients)
                .map(|client| (client.id, client.transport.events().clone(), client.signals_in.clone()))
                .collect();
            let feedback_repeat = self
                .gamepads
                .as_ref()
                .and_then(Gamepads::repeat_at)
                .map_or_else(crossbeam_channel::never, crossbeam_channel::at);
            let mut select = Select::new();
            select.recv(stop);
            select.recv(connections);
            select.recv(notices);
            select.recv(user_notices);
            select.recv(&ticker);
            select.recv(&motors);
            select.recv(&feedback_repeat);
            select.recv(&console_outcomes);
            for (_, events, signals) in &clients {
                select.recv(events);
                select.recv(signals);
            }
            let operation = select.select();
            match operation.index() {
                0 => {
                    let _ = operation.recv(stop);
                    break;
                }
                1 => match operation.recv(connections) {
                    Ok(connection) => self.connection(connection),
                    Err(_) => break,
                },
                2 => match operation.recv(notices) {
                    Ok(notice) => self.agent_notice(notice),
                    Err(_) => break,
                },
                3 => match operation.recv(user_notices) {
                    Ok(notice) => self.user_notice(notice),
                    Err(_) => break,
                },
                4 => {
                    let _ = operation.recv(&ticker);
                    self.tick();
                }
                5 => {
                    // The loop holds a sender, so the channel stays open.
                    if let Ok(motors) = operation.recv(&motors) {
                        self.gamepad_motors(motors);
                    }
                }
                6 => {
                    let _ = operation.recv(&feedback_repeat);
                    self.repeat_gamepad_feedback();
                }
                7 => {
                    // The pipe server holds a sender for the life of the runtime.
                    if let Ok(outcome) = operation.recv(&console_outcomes) {
                        self.console_outcome(outcome);
                    }
                }
                index => {
                    let (id, events, signals) = &clients[(index - HOST_SOURCES) / 2];
                    if (index - HOST_SOURCES) % 2 == 0 {
                        match operation.recv(events) {
                            Ok(event) => self.transport_event(*id, event),
                            Err(_) => self.end_client(*id, ByeReason::ConnectionLost, "the transport stopped"),
                        }
                    } else {
                        match operation.recv(signals) {
                            Ok(signal) => self.signal(*id, signal),
                            Err(_) => self.end_client(
                                *id,
                                ByeReason::ConnectionLost,
                                "the client closed the signaling connection",
                            ),
                        }
                    }
                }
            }
        }
        self.shutdown(notices);
    }

    /// A new connection replaces the connected client of the same device,
    /// joins the running session, or starts one.
    fn connection(&mut self, connection: IncomingConnection) {
        let fingerprint = decode_device_key(&connection.device_key).ok().map(|key| Fingerprint::of(&key));
        if let Some(session) = &self.session {
            let same_device = session
                .clients
                .iter()
                .find(|client| Some(client.host.client_fingerprint()) == fingerprint)
                .map(|client| client.id);
            if let Some(id) = same_device {
                self.end_client(id, ByeReason::Replaced, "replaced by a new connection from the same device");
            } else if !self.config.session_joining {
                self.refuse(&connection, ByeReason::Busy, "the host serves another device");
                return;
            } else if session.clients.len() >= MAX_CLIENTS {
                self.refuse(&connection, ByeReason::Busy, "the session has as many clients as the host allows");
                return;
            }
        }
        if let Err(report) = arc_session::version::check(connection.protocol_major, 0) {
            let message = format!("{} (update the {})", report.message, report.update_side);
            self.refuse(&connection, ByeReason::for_report(&report), &message);
            return;
        }
        match self.start_client(&connection) {
            Ok(client) => {
                tracing::info!(
                    origin = %connection.origin,
                    device = %connection.device_name,
                    client = client.id,
                    joined = self.session.is_some(),
                    "client connected"
                );
                self.audit.record(
                    "connection",
                    json!({
                        "origin": connection.origin.to_string(),
                        "device_name": connection.device_name,
                        "device": client.fingerprint_hex(),
                    }),
                );
                self.session.get_or_insert_with(Session::new).clients.push(client);
            }
            Err(error) => self.refuse(&connection, ByeReason::Error, &format!("{error:#}")),
        }
    }

    /// Turns a connection away with a bye and records it in the audit log.
    fn refuse(&mut self, connection: &IncomingConnection, reason: ByeReason, message: &str) {
        tracing::warn!(origin = %connection.origin, ?reason, "connection refused: {message}");
        self.audit.record(
            "connection_refused",
            json!({ "origin": connection.origin.to_string(), "device_name": connection.device_name, "reason": message }),
        );
        let _ = connection.signals_out.send(Signal::Bye { reason, message: message.to_string() });
    }

    /// Checks the client's signature over its offer, answers it, and starts
    /// the transport. Sign-in follows on the control channel.
    fn start_client(&mut self, connection: &IncomingConnection) -> anyhow::Result<Client> {
        let client_key = decode_device_key(&connection.device_key)?;
        verify_description(&client_key, PeerRole::Client, &connection.offer_sdp, &connection.offer_signature)?;
        let transport = Transport::start(TransportConfig {
            ice_ports: self.config.ice_ports(),
            initial_bitrate_kbps: INITIAL_BITRATE_KBPS,
            ice_servers: connection.ice.servers.clone(),
            candidate_policy: connection.ice.policy,
            proxy: connection.ice.proxy.clone(),
            port_mapping: connection.ice.port_mapping,
        })?;
        let answer = transport.accept_offer(connection.offer_sdp.clone())?;
        let signature = sign_description(&*self.key, PeerRole::Host, &answer)?;
        connection
            .signals_out
            .send(Signal::Answer { sdp: answer, signature })
            .map_err(|_| anyhow!("the client left during the handshake"))?;
        let info = HostInfo {
            device_name: self.device_name.clone(),
            app_version: arc_build_info::VERSION.into(),
            encoders: self.agent_ready.as_ref().map(|ready| ready.encoders.clone()).unwrap_or_default(),
            sign_in_methods: self.config.sign_in_methods(),
            max_displays: MAX_DISPLAYS,
            instance_id: self.instance_id,
            mac_addresses: crate::discovery::wake_mac_addresses(),
            pen_input: true,
            touch_input: true,
            gamepad_input: self.gamepads_available(),
            host_chooses_codec: !self.config.clients_choose_codec,
            console_sign_in: crate::install::credential_provider_registered(),
        };
        let host = HostSession::new(info, self.host_fingerprint, client_key, connection.origin.address());
        let id = self.next_client;
        self.next_client += 1;
        Ok(Client {
            id,
            host,
            transport,
            signals_in: connection.signals_in.clone(),
            signals_out: connection.signals_out.clone(),
            client_key,
            client_name: connection.device_name.clone(),
            participant_name: String::new(),
            origin: connection.origin.clone(),
            started: Instant::now(),
            settings: StreamSettings::default(),
            estimate_kbps: INITIAL_BITRATE_KBPS,
            wants_video: false,
            mids: HashMap::new(),
            audio_negotiated: false,
            offer: None,
            receiving: false,
            notice: String::new(),
            client_paused: HashSet::new(),
            admission_paused: false,
            path: PathStatistics::default(),
            microphone: false,
            last_input: Instant::now(),
            end_warning: None,
            file_refusals: FileTransfers::new(ReceivePolicy::Refused {
                reason: FileRefusal::NoDestination,
                message: "nobody is signed in on the host".into(),
            }),
            cursor_shapes: VecDeque::new(),
            approval: None,
        })
    }

    /// A client leaves the session, and the others continue. Input it owned
    /// goes up, and the clipboard and file transfer stop until another
    /// client takes input. The last client's leaving ends the session.
    fn end_client(&mut self, id: ClientId, reason: ByeReason, message: &str) {
        let Some(session) = self.session.as_ref() else {
            return;
        };
        if session.clients.len() == 1 && session.clients[0].id == id {
            self.end_session(reason, message);
            return;
        }
        let was_controlling = session.controller().is_some_and(|controller| controller.id == id);
        self.microphone(id, false);
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let Some(index) = session.clients.iter().position(|client| client.id == id) else {
            return;
        };
        let client = session.clients.remove(index);
        let was_signed_in = client.signed_in();
        self.client_gone(client, reason, message);
        if was_controlling {
            self.agent.send(Command::ResetInput(true));
            self.control_changed(Some(id), None);
        }
        if was_signed_in {
            self.apply_encoder_settings();
            self.apply_audio();
            self.apply_bitrates();
            self.apply_pauses();
            self.send_participants();
        }
    }

    /// Closes a client's connection and records its end.
    fn client_gone(&mut self, mut client: Client, reason: ByeReason, message: &str) {
        client.host.end();
        if let Some(approval) = &client.approval {
            self.user.send(UserCommand::CloseApproval(approval.request));
        }
        self.media.detach(client.id);
        if let Some(token) = client.host.resume_token() {
            self.resume.session_ended(token, Instant::now());
        }
        tracing::info!(origin = %client.origin, client = client.id, ?reason, details = message, "client left");
        self.audit.record(
            "session_end",
            json!({
                "device": client.fingerprint_hex(),
                "device_name": client.client_name,
                "origin": client.origin.to_string(),
                "reason": message,
                "seconds": client.started.elapsed().as_secs(),
            }),
        );
        let _ = client.signals_out.send(Signal::Bye { reason, message: message.to_string() });
    }

    /// Ends the running session and every client's connection. The agent
    /// stops streaming and sound, releases held input, and stops sharing
    /// the clipboard. Virtual displays go back to the saved topology, unless
    /// the lead client asked to keep them. A session that ended on purpose
    /// restores at once, and a lost or replaced connection after the resume
    /// window, because its client may come back.
    fn end_session(&mut self, reason: ByeReason, message: &str) {
        let Some(session) = self.session.take() else {
            return;
        };
        if session.lead().is_some() {
            self.agent.send(Command::StopStream(true));
            self.agent.send(Command::StopAudio(true));
            if session.clients.iter().any(|client| client.microphone) {
                self.agent.send(Command::StopMicrophone(true));
            }
            self.agent.send(Command::ResetInput(true));
            self.agent.send(Command::ClipboardSettings(self.config.clipboard_settings(false)));
            self.user.send(UserCommand::SessionEnded(true));
        }
        self.remove_gamepads();
        let keep = self.config.keep_virtual_displays
            && session.request.as_ref().is_some_and(|request| request.keep_after_disconnect);
        for client in session.clients {
            self.client_gone(client, reason, message);
        }
        self.media.clear();
        self.broker.presence(Vec::new());
        tracing::info!(?reason, details = message, "session ended");
        if self.paths.display_restore.exists() && !keep {
            if matches!(reason, ByeReason::ConnectionLost | ByeReason::Replaced) {
                self.restore_at = Some(Instant::now() + RESTORE_DELAY);
            } else {
                self.restore_at = None;
                self.begin_restore(AfterRestore::Nothing);
            }
        }
        if let Some(after) = &mut self.restoring {
            *after = AfterRestore::Nothing;
        }
    }

    fn tick(&mut self) {
        let now = Instant::now();
        if self.session.is_none() && self.restore_at.is_some_and(|at| at <= now) {
            self.restore_at = None;
            self.begin_restore(AfterRestore::Nothing);
        }
        self.limiter.purge(now);
        self.resume.purge(now);
        self.check_approvals(now);
        self.check_session_limits(now);
    }

    /// Ends the connection of a client that reached the idle timeout or the
    /// time limit, and warns the client a minute before, design document 06.
    fn check_session_limits(&mut self, now: Instant) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let mut reached = Vec::new();
        for client in session.clients.iter_mut().filter(|client| client.signed_in()) {
            if !client.host.may_control() {
                client.last_input = now;
            }
            let idle =
                self.config.idle_timeout().map(|timeout| (client.last_input + timeout, SessionEndReason::IdleTimeout));
            let time_limit = self
                .config
                .session_time_limit()
                .zip(client.host.signed_in_at())
                .map(|(limit, signed_in_at)| (signed_in_at + limit, SessionEndReason::TimeLimit));
            let Some((end_at, reason)) = idle.into_iter().chain(time_limit).min_by_key(|(end_at, _)| *end_at) else {
                continue;
            };
            if now >= end_at {
                reached.push((client.id, reason));
            } else if end_at - now <= END_WARNING && client.end_warning != Some(reason) {
                client.end_warning = Some(reason);
                let seconds_left = (end_at - now).as_millis().div_ceil(1000) as u32;
                tracing::info!(client = client.id, ?reason, seconds_left, "the session ends soon");
                client.send(Body::SessionEndWarning(SessionEndWarning {
                    reason: reason as i32,
                    seconds_left,
                    withdrawn: false,
                }));
            }
        }
        for (id, reason) in reached {
            match reason {
                SessionEndReason::IdleTimeout => {
                    self.end_client(id, ByeReason::IdleTimeout, "the session sent no input for the host's idle timeout")
                }
                _ => self.end_client(id, ByeReason::TimeLimit, "the session reached the host's time limit"),
            }
        }
    }

    /// Someone used this computer's own keyboard or mouse within the time the
    /// host settings name, so new sessions are refused.
    fn computer_in_use(&self) -> bool {
        let window = Duration::from_secs(self.config.local_use_refusal_seconds as u64);
        !window.is_zero() && self.last_local_input.is_some_and(|at| at.elapsed() < window)
    }

    /// Ends the session and puts the physical monitors back before the
    /// supervisor stops the agent.
    fn shutdown(&mut self, notices: &Receiver<AgentNotice>) {
        self.end_session(ByeReason::Shutdown, "the host is shutting down");
        if self.paths.display_restore.exists() && self.agent_ready.is_some() {
            // Ending the session started the restore, unless the lead client
            // asked to keep its virtual displays.
            self.begin_restore(AfterRestore::Nothing);
            let deadline = Instant::now() + SHUTDOWN_RESTORE_TIMEOUT;
            loop {
                match notices.recv_deadline(deadline) {
                    Ok(AgentNotice::Event(arc_proto::v1::agent_event::Body::TopologyRestored(_))) => break,
                    Ok(AgentNotice::Stopped) | Err(_) => break,
                    Ok(_) => {}
                }
            }
        }
        self.turn_off_vdd();
    }

    fn send_to(&self, id: ClientId, body: Body) {
        if let Some(client) = self.session.as_ref().and_then(|session| session.client(id)) {
            client.send(body);
        }
    }

    fn send_error(&self, id: ClientId, code: ErrorCode, message: impl Into<String>) {
        self.send_to(id, error_body(code, message));
    }

    /// Tells every signed-in client who shares the session and who owns
    /// input, design document 18, and the broker who uses the host, design
    /// document 19.
    fn send_participants(&self) {
        let Some(session) = &self.session else {
            return;
        };
        let participants: Vec<Participant> = session
            .signed_in_clients()
            .map(|client| Participant {
                id: client.id,
                name: client.participant_name.clone(),
                device_name: client.client_name.clone(),
                role: client.host.role() as i32,
                owns_input: client.host.may_control(),
            })
            .collect();
        self.broker.presence(participants.iter().map(|participant| participant.name.clone()).collect());
        for client in session.signed_in_clients() {
            client.send(Body::Participants(Participants { participants: participants.clone(), your_id: client.id }));
        }
    }

    /// Takes the session's flow and leaves it idle. `None` without a session.
    fn take_flow(&mut self) -> Option<Flow> {
        self.session.as_mut().map(|session| std::mem::replace(&mut session.flow, Flow::Idle))
    }

    fn set_flow(&mut self, flow: Flow) {
        if let Some(session) = self.session.as_mut() {
            session.flow = flow;
        }
    }
}
