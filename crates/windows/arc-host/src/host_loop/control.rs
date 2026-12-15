// SPDX-License-Identifier: MPL-2.0

//! Control messages, data channels, transport events, and agent events.

use std::fs::File;
use std::io::{Read, Seek, SeekFrom};
use std::path::Path;
use std::time::{Duration, Instant};

use arc_audio::host_sound_kbps;
use arc_ipc_win::clock;
use arc_proto::Message;
use arc_proto::channel::Channel;
use arc_proto::input::InputRecord;
use arc_proto::v1::agent_command::Body as Command;
use arc_proto::v1::agent_event::Body as Event;
use arc_proto::v1::control_message::Body;
use arc_proto::v1::user_command::Body as UserCommand;
use arc_proto::v1::{
    AgentError, AgentReady, ClipboardMessage, ControlMessage, CursorMessage, CursorShape, DisplayMode, DisplayOffer,
    EncoderStatistics, ErrorCode, ErrorReport, HostLogTail, HostStatistics, InputRecords, LocalRestoreShortcut,
    ParticipantPointer, PauseCapture, PresencePointer, RequestKeyframe, Role, StartAudio, StartMicrophone,
    StreamSettings, VideoPause, VirtualDisplayAbsence, clipboard_message, cursor_message,
};
use arc_session::bandwidth::{desired_kbps, per_display_kbps, session_target_kbps};
use arc_session::signaling::{ByeReason, Signal};
use arc_session::{HostAction, SignInKind, SignInServices};
use arc_transport::TransportEvent;
use serde_json::json;

use super::{Client, ClientId, Flow, HostLoop, MAX_DISPLAYS, Session, Standing, error_body};
use crate::agent::AgentNotice;
use crate::audit;

/// Largest virtual display, 8K.
pub(super) const MAX_VIRTUAL_WIDTH: u32 = 7680;
pub(super) const MAX_VIRTUAL_HEIGHT: u32 = 4320;

/// The most channels the client plays, 0 when its hello names none.
fn client_audio_channels(client: &Client) -> u32 {
    client.host.client_hello().map_or(0, |hello| hello.audio_channels)
}

/// Bitrate of a client's sound track, 0 while its sound is off. For
/// surround speakers it is the rate of the channels the capture asks for,
/// the most the agent sends, since a captured endpoint with fewer speakers
/// lowers it.
fn audio_kbps(session: &Session, client: &Client) -> u32 {
    match (&session.audio, client.settings.audio_enabled) {
        (Some(audio), true) => host_sound_kbps(audio.max_channels, audio.high_quality),
        _ => 0,
    }
}

/// The sound capture for the signed-in clients with sound on, `None` when
/// no client has sound on. The first of them picks the endpoint and the
/// quality, and the capture has no more channels than the client with the
/// fewest plays, because every client gets the same sound.
fn wanted_audio(session: &Session) -> Option<StartAudio> {
    let listeners: Vec<&Client> = session.signed_in_clients().filter(|client| client.settings.audio_enabled).collect();
    let max_channels = listeners.iter().map(|client| client_audio_channels(client)).min()?;
    Some(StartAudio {
        endpoint_id: listeners[0].settings.audio_endpoint_id.clone(),
        high_quality: listeners[0].settings.high_audio_quality,
        max_channels,
    })
}

/// The encoder target of each display, the smallest share any signed-in
/// client takes of its own rate, because every client gets the same
/// stream. `None` without a signed-in client.
pub(super) fn shared_display_kbps(session: &Session) -> Option<u32> {
    let displays = session.targets.len().max(1) as u32;
    session
        .signed_in_clients()
        .map(|client| {
            let client_kbps = session_target_kbps(&client.settings, client.estimate_kbps);
            per_display_kbps(client_kbps, audio_kbps(session, client), displays)
        })
        .min()
}

impl HostLoop {
    pub(super) fn signal(&mut self, id: ClientId, signal: Signal) {
        match signal {
            Signal::Answer { sdp, signature } => self.answer(id, sdp, signature),
            Signal::Candidate { candidate } => {
                let Some(client) = self.session.as_ref().and_then(|session| session.client(id)) else {
                    return;
                };
                if let Err(error) = client.transport.add_remote_candidate(candidate) {
                    tracing::warn!(client = id, "the client's candidate was not added: {error}");
                }
            }
            Signal::Bye { reason, message } => {
                // The client's reason tells a deliberate end from a lost
                // connection that the client may resume.
                self.end_client(id, reason, &format!("the client ended the session ({reason:?}): {message}"))
            }
            Signal::Hello { .. } | Signal::Offer { .. } => {
                tracing::warn!(client = id, "unexpected signal during a session")
            }
        }
    }

    pub(super) fn transport_event(&mut self, id: ClientId, event: TransportEvent) {
        match event {
            // Brokered sessions trickle the candidates of STUN and TURN
            // servers. Direct-mode sessions get only the end of gathering.
            TransportEvent::LocalCandidate(candidate) => {
                if let Some(client) = self.session.as_ref().and_then(|session| session.client(id)) {
                    let _ = client.signals_out.send(Signal::Candidate { candidate });
                }
            }
            TransportEvent::Connected => tracing::info!(client = id, "peer connection established"),
            TransportEvent::Disconnected => {
                self.end_client(id, ByeReason::ConnectionLost, "the connection to the client was lost")
            }
            TransportEvent::ChannelOpen(channel) => tracing::debug!(channel = channel.label(), "data channel open"),
            TransportEvent::ChannelClosed(channel) => tracing::debug!(channel = channel.label(), "data channel closed"),
            TransportEvent::ChannelData(channel, data) => self.channel_data(id, channel, data),
            TransportEvent::KeyframeRequest { display: display_id } => {
                tracing::debug!(client = id, display = display_id, "the client asked for a keyframe");
                self.agent.send(Command::RequestKeyframe(RequestKeyframe { display: display_id }));
            }
            TransportEvent::BitrateEstimate { kbps } => {
                if let Some(client) = self.session.as_mut().and_then(|session| session.client_mut(id)) {
                    client.estimate_kbps = kbps;
                }
                self.apply_bitrates();
            }
            TransportEvent::CaptureAdmission { paused } => {
                let Some(client) = self.session.as_mut().and_then(|session| session.client_mut(id)) else {
                    return;
                };
                client.admission_paused = paused;
                self.apply_pauses();
            }
            TransportEvent::Path(path) => {
                let Some(client) = self.session.as_mut().and_then(|session| session.client_mut(id)) else {
                    return;
                };
                if path.route != client.path.route
                    && let Some(route) = &path.route
                {
                    tracing::info!(client = id, local = %route.local, remote = %route.remote, protocol = %route.protocol, relay = ?route.relay, "media route");
                }
                client.path = path;
            }
            TransportEvent::Closed => self.end_client(id, ByeReason::ConnectionLost, "the connection closed"),
            TransportEvent::Audio(audio) => {
                if self.session.as_ref().and_then(|session| session.client(id)).is_some_and(|client| client.microphone)
                {
                    self.agent.send(Command::MicrophonePacket(audio.data.to_vec()));
                }
            }
            TransportEvent::Video(_) => tracing::debug!("the client sent video, which hosts ignore"),
        }
    }

    /// Tells the agent which streamed displays capture. Every client gets
    /// the same stream, so all displays wait while the network queue of any
    /// client stands, and a display waits while every client that gets the
    /// stream paused it.
    pub(super) fn apply_pauses(&self) {
        let Some(session) = &self.session else {
            return;
        };
        let admission_paused = session.clients.iter().any(|client| client.admission_paused);
        for streamed in &session.streamed {
            let hidden = session
                .clients
                .iter()
                .filter(|client| client.receiving)
                .all(|client| client.client_paused.contains(&streamed.display));
            let paused = admission_paused || hidden;
            self.agent.send(Command::PauseCapture(PauseCapture { display: streamed.display, paused }));
        }
    }

    /// The client hid or showed a display's window. A display that shows
    /// again starts with a keyframe, because the client may have dropped
    /// its decoder while the window was hidden.
    fn video_pause(&mut self, id: ClientId, pause: VideoPause) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let Some(client) = session.clients.iter_mut().find(|client| client.id == id) else {
            return;
        };
        if pause.paused {
            client.client_paused.insert(pause.display);
        } else {
            client.client_paused.remove(&pause.display);
        }
        tracing::info!(
            client = id,
            display = pause.display,
            paused = pause.paused,
            "the client paused or resumed video"
        );
        // Each client has its own connection and bandwidth estimate.
        let all_paused = session.streamed.iter().all(|streamed| client.client_paused.contains(&streamed.display));
        if let Err(error) = client.transport.set_video_paused(all_paused) {
            tracing::debug!(%error, client = id, "video pause not passed to the transport");
        }
        self.apply_pauses();
        if !pause.paused {
            self.agent.send(Command::RequestKeyframe(RequestKeyframe { display: pause.display }));
        }
    }

    /// The client removed its own pairing. Its resume tokens go too, so
    /// the device needs a new sign-in with a host account.
    fn remove_access(&mut self, id: ClientId) {
        let Some(client) = self.session.as_ref().and_then(|session| session.client(id)) else {
            return;
        };
        let device = client.host.client_fingerprint();
        let result = self.paired.unpair(&device);
        self.resume.revoke_device(device);
        self.audit.record(
            "access_removed",
            json!({ "device": device.to_hex(), "device_name": client.client_name, "saved": result.is_ok() }),
        );
        match result {
            Ok(()) => self.end_client(id, ByeReason::AccessRemoved, "the device removed its access"),
            Err(error) => {
                tracing::warn!(%error, "the pairing could not be removed");
                self.end_client(id, ByeReason::Error, &format!("the pairing could not be removed: {error}"));
            }
        }
    }

    fn channel_data(&mut self, id: ClientId, channel: Channel, data: Vec<u8>) {
        match channel {
            Channel::Control => match ControlMessage::decode(data.as_slice()) {
                Ok(message) => self.control_message(id, message),
                Err(error) => {
                    self.send_error(id, ErrorCode::InvalidMessage, format!("control message does not decode: {error}"))
                }
            },
            Channel::Input | Channel::Pointer | Channel::Pen => self.input(id, channel, data),
            Channel::Clipboard => self.clipboard_from_client(id, data),
            Channel::Files => self.files_from_client(id, data),
            Channel::Gamepad => self.gamepad_from_client(id, data),
            Channel::Presence => self.relay_pointer(id, data),
            Channel::Cursor | Channel::CursorPos => {
                tracing::debug!(channel = channel.label(), "the client sent on a host channel")
            }
        }
    }

    /// Relays the pointer of a signed-in client without input to the other
    /// clients, design document 18.
    fn relay_pointer(&self, id: ClientId, data: Vec<u8>) {
        let Some(session) = &self.session else {
            return;
        };
        if !session.client(id).is_some_and(|client| client.signed_in() && !client.host.may_control()) {
            return;
        }
        let pointer = match PresencePointer::decode(data.as_slice()) {
            Ok(pointer) => pointer,
            Err(error) => {
                self.send_error(id, ErrorCode::InvalidMessage, format!("pointer presence does not decode: {error}"));
                return;
            }
        };
        let relayed = ParticipantPointer {
            participant: id,
            display: pointer.display,
            x: pointer.x,
            y: pointer.y,
            visible: pointer.visible,
        }
        .encode_to_vec();
        for client in session.signed_in_clients().filter(|client| client.id != id) {
            if let Err(error) = client.transport.send(Channel::Presence, relayed.clone()) {
                tracing::debug!(%error, client = client.id, "pointer presence not relayed");
            }
        }
    }

    fn control_message(&mut self, id: ClientId, message: ControlMessage) {
        let computer_in_use = self.computer_in_use();
        let before = self.standing(id);
        let Some(client) = self.session.as_mut().and_then(|session| session.client_for_sign_in(id)) else {
            return;
        };
        let mut services = SignInServices {
            authenticator: &self.authenticator,
            paired: &mut self.paired,
            limiter: &mut self.limiter,
            resume: &mut self.resume,
            now: Instant::now(),
            unix_time: audit::unix_time(),
            computer_in_use,
        };
        let actions = client.host.handle(message, &mut services, clock::now_micros());
        self.session_actions(id, before, actions);
    }

    /// Which client owns input and whether the client is signed in, taken
    /// before its session handles a message.
    pub(super) fn standing(&self, id: ClientId) -> Standing {
        let session = self.session.as_ref();
        Standing {
            controller: session.and_then(Session::controller).map(|client| client.id),
            signed_in: session.and_then(|session| session.client(id)).is_some_and(Client::signed_in),
        }
    }

    /// Carries out a client's session actions. A client that takes input
    /// takes it from the client that had it, design document 18. Every
    /// client hears of a sign-in and of a change of input.
    pub(super) fn session_actions(&mut self, id: ClientId, before: Standing, actions: Vec<HostAction>) {
        for action in actions {
            self.host_action(id, action);
        }
        let owns_input = self
            .session
            .as_ref()
            .and_then(|session| session.client(id))
            .is_some_and(|client| client.host.may_control());
        if owns_input {
            self.take_input_from_others(id);
        }
        let after = self.standing(id);
        if after.controller != before.controller {
            self.control_changed(before.controller, after.controller);
        }
        if after.controller != before.controller || after.signed_in != before.signed_in {
            self.send_participants();
        }
    }

    /// Releases input from every client other than the one that took it.
    fn take_input_from_others(&mut self, id: ClientId) {
        let others: Vec<ClientId> = self
            .session
            .iter()
            .flat_map(|session| &session.clients)
            .filter(|client| client.id != id && client.host.may_control())
            .map(|client| client.id)
            .collect();
        for other in others {
            let Some(client) = self.session.as_mut().and_then(|session| session.client_mut(other)) else {
                continue;
            };
            tracing::info!(from = other, to = id, "input moves to another client");
            for action in client.host.release_input() {
                self.host_action(other, action);
            }
        }
    }

    /// Input moved between clients, or a client took or gave it up. The
    /// clipboard, file transfer, the microphone, and game controllers follow
    /// input, design documents 11, 12, 13, and 16. Clipboard sharing restarts
    /// when input moves between clients, so the host drops what the previous
    /// client offered. The next client announces its own controllers.
    pub(super) fn control_changed(&mut self, before: Option<ClientId>, after: Option<ClientId>) {
        // A client that starts view-only signs in with input and gives it up
        // right after, so the audit shows it here.
        let device = |id: Option<ClientId>| {
            id.and_then(|id| self.session.as_ref().and_then(|session| session.client(id))).map(Client::fingerprint_hex)
        };
        let (from_device, to_device) = (device(before), device(after));
        tracing::info!(from = ?before, to = ?after, "input owner changed");
        self.audit.record("input_owner", json!({ "from_device": from_device, "to_device": to_device }));
        if let Some(before) = before {
            self.agent.send(Command::ClipboardSettings(self.config.clipboard_settings(false)));
            self.microphone(before, false);
            self.user.send(UserCommand::CancelFiles("the client no longer owns input".into()));
            self.remove_gamepads();
        }
        if after.is_some() {
            self.agent.send(Command::ClipboardSettings(self.config.clipboard_settings(true)));
            if let Some(session) = self.session.as_mut() {
                session.files_client = after;
            }
        }
        self.send_file_policy();
    }

    fn host_action(&mut self, id: ClientId, action: HostAction) {
        match action {
            HostAction::Send(body) => self.send_to(id, body),
            HostAction::SignedIn { role, account, kind } => self.signed_in(id, role, &account, kind),
            HostAction::SignInFailed { kind, failure, reason } => {
                let Some(client) = self.session.as_ref().and_then(|session| session.client(id)) else {
                    return;
                };
                tracing::info!(client = id, method = ?kind, failure = failure.as_str_name(), reason, "sign-in failed");
                self.audit.record(
                    "sign_in_failed",
                    json!({
                        "device": client.fingerprint_hex(),
                        "device_name": client.client_name,
                        "origin": client.origin.to_string(),
                        "method": format!("{kind:?}"),
                        "failure": failure.as_str_name(),
                        "reason": reason,
                    }),
                );
            }
            HostAction::DisplayRequest(request) => self.display_request(id, request),
            HostAction::StreamSettings(settings) => self.stream_settings(id, settings),
            HostAction::InputReleased => self.agent.send(Command::ReleaseAllInput(true)),
            HostAction::SecureAttention => {
                if let Some(client) = self.session.as_ref().and_then(|session| session.client(id)) {
                    self.audit.record(
                        "secure_attention",
                        json!({ "device": client.fingerprint_hex(), "account": client.host.account() }),
                    );
                }
                arc_input_win::send_sas();
            }
            HostAction::FocusLockKeys(keys) => self.agent.send(Command::FocusLockKeys(keys)),
            HostAction::FrameTimes(times) => tracing::trace!(display = times.display, "frame times"),
            HostAction::VideoPause(pause) => self.video_pause(id, pause),
            HostAction::RemoveAccess => self.remove_access(id),
            HostAction::SendLogs => self.send_logs(id),
            HostAction::Microphone(on) => self.microphone(id, on),
            HostAction::GamepadArrived(arrived) => self.gamepad_arrived(id, arrived),
            HostAction::GamepadRemoved(index) => self.gamepad_removed(index),
            HostAction::ConsoleSignIn(request) => self.console_sign_in(id, request),
            HostAction::AskApproval(request) => self.ask_approval(id, request),
            HostAction::End(report) => {
                let message = report.message.clone();
                let reason = ByeReason::for_report(&report);
                self.send_to(id, Body::Error(report));
                self.end_client(id, reason, &message);
            }
        }
    }

    /// Audits the sign-in, hands the agent the local restore shortcut, and
    /// offers the displays. The monitor layout only goes to signed-in clients.
    fn signed_in(&mut self, id: ClientId, role: Role, account: &str, kind: SignInKind) {
        let Some(client) = self.session.as_mut().and_then(|session| session.client_mut(id)) else {
            return;
        };
        // An attended request named the person when it asked.
        if kind != SignInKind::AttendedApproval {
            client.participant_name = account.to_string();
        }
        let version = client.host.client_hello().map(|hello| hello.app_version.as_str());
        tracing::info!(client = id, account, ?role, ?kind, version, "signed in");
        self.audit.record(
            "sign_in",
            json!({
                "device": client.fingerprint_hex(),
                "device_name": client.client_name,
                "origin": client.origin.to_string(),
                "account": account,
                "role": format!("{role:?}"),
                "method": format!("{kind:?}"),
            }),
        );
        self.agent.send(Command::LocalRestoreShortcut(LocalRestoreShortcut {
            virtual_keys: self.config.restore_shortcut.clone(),
        }));
        let absence = self.vdd_device().err();
        let mut modes = vec![DisplayMode::HostDisplays as i32];
        if absence.is_none() {
            modes.push(DisplayMode::VirtualDisplaysOnly as i32);
        }
        self.send_to(
            id,
            Body::DisplayOffer(DisplayOffer {
                modes,
                monitors: self.monitors.clone(),
                max_virtual_displays: if absence.is_none() { MAX_DISPLAYS } else { 0 },
                max_virtual_width: MAX_VIRTUAL_WIDTH,
                max_virtual_height: MAX_VIRTUAL_HEIGHT,
                default_scale_percent: 100,
                virtual_display_absence: absence.unwrap_or(VirtualDisplayAbsence::Unspecified) as i32,
                keeps_virtual_displays: self.config.keep_virtual_displays,
            }),
        );
        if let Some(keys) = &self.lock_keys {
            self.send_to(id, Body::LockKeys(*keys));
        }
        if let Some(hint) = &self.capture_hint {
            self.send_to(id, Body::CaptureHint(*hint));
        }
        if let Some(endpoints) = &self.audio_endpoints {
            self.send_to(id, Body::AudioEndpoints(endpoints.clone()));
        }
        if let (Some(shape), Some(client)) =
            (&self.cursor_shape, self.session.as_mut().and_then(|session| session.client_mut(id)))
        {
            send_cursor_shape(client, shape);
        }
    }

    fn stream_settings(&mut self, id: ClientId, settings: StreamSettings) {
        let Some(client) = self.session.as_mut().and_then(|session| session.client_mut(id)) else {
            return;
        };
        client.settings = settings;
        self.apply_encoder_settings();
        self.apply_audio();
        self.apply_bitrates();
    }

    /// The lead client's frame rate limit and quality go to the encoders.
    pub(super) fn apply_encoder_settings(&mut self) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let Some(lead) = session.lead() else {
            return;
        };
        let (frame_rate_limit, quality) = (lead.settings.frame_rate_limit, lead.settings.quality);
        if frame_rate_limit != session.frame_rate_limit {
            session.frame_rate_limit = frame_rate_limit;
            self.agent.send(Command::FrameRateLimit(frame_rate_limit));
        }
        if quality != session.quality {
            session.quality = quality;
            self.agent.send(Command::QualityPreference(quality));
        }
    }

    /// Starts, changes, or stops the sound capture after a client changed
    /// its sound settings, signed in, or left. Each client's transport gets
    /// the sound while the client has it on.
    pub(super) fn apply_audio(&mut self) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        for client in &session.clients {
            self.media.set_audio(client.id, client.signed_in() && client.settings.audio_enabled);
        }
        let wanted = wanted_audio(session);
        if wanted == session.audio {
            return;
        }
        self.agent.send(match &wanted {
            Some(start) => Command::StartAudio(start.clone()),
            None => Command::StopAudio(true),
        });
        session.audio = wanted;
    }

    /// Tells the encoders the shared stream's rate and each transport's
    /// bandwidth estimator its client's own rate.
    pub(super) fn apply_bitrates(&mut self) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        if let Some(display_kbps) = shared_display_kbps(session) {
            session.display_kbps = display_kbps;
            for display in &session.streamed {
                self.agent.send(Command::SetBitrate(arc_proto::v1::SetBitrate {
                    display: display.display,
                    bitrate_kbps: display_kbps,
                }));
            }
        }
        for client in &session.clients {
            if let Err(error) = client.transport.set_desired_bitrate(desired_kbps(&client.settings)) {
                tracing::debug!(%error, client = client.id, "desired bitrate not passed to the transport");
            }
        }
    }

    /// Keyboard and pointer records reach the agent only from the client
    /// that owns input, and only when every record decodes.
    fn input(&mut self, id: ClientId, channel: Channel, data: Vec<u8>) {
        let Some(client) = self.session.as_mut().and_then(|session| session.client_mut(id)) else {
            return;
        };
        if !client.host.may_control() {
            return;
        }
        if let Err(error) = InputRecord::decode_all(&data) {
            client.send(error_body(ErrorCode::InvalidMessage, format!("input records do not decode: {error}")));
            return;
        }
        client.input_arrived();
        let records = InputRecords { records: data };
        // Pen and touch records go with the pointer records, and the agent tells them apart by their record type.
        self.agent.send(if channel == Channel::Input { Command::Input(records) } else { Command::Pointer(records) });
    }

    fn clipboard_from_client(&mut self, id: ClientId, data: Vec<u8>) {
        let Some(client) = self.session.as_ref().and_then(|session| session.client(id)) else {
            return;
        };
        if !client.host.may_control() {
            return;
        }
        let message = match ClipboardMessage::decode(data.as_slice()) {
            Ok(message) => message,
            Err(error) => {
                client
                    .send(error_body(ErrorCode::InvalidMessage, format!("clipboard message does not decode: {error}")));
                return;
            }
        };
        // The client asks for the host's clipboard, so the content travels to the client.
        if let Some(clipboard_message::Body::Request(request)) = &message.body {
            self.audit.record(
                "clipboard",
                json!({ "device": client.fingerprint_hex(), "direction": "to_client", "formats": request.mimes }),
            );
        }
        self.agent.send(Command::Clipboard(message));
    }

    /// The host's clipboard travels only to and from the client that owns input.
    fn clipboard_to_client(&mut self, message: ClipboardMessage) {
        let Some(client) = self.session.as_ref().and_then(Session::controller) else {
            return;
        };
        // An app on the host pastes, so the client's content travels to the host.
        if let Some(clipboard_message::Body::Request(request)) = &message.body {
            self.audit.record(
                "clipboard",
                json!({ "device": client.fingerprint_hex(), "direction": "to_host", "formats": request.mimes }),
            );
        }
        if let Err(error) = client.transport.send(Channel::Clipboard, message.encode_to_vec()) {
            tracing::debug!(%error, "clipboard message not sent");
        }
    }

    /// Sends agent output to every signed-in client.
    fn forward(&self, channel: Channel, data: Vec<u8>) {
        let Some(session) = &self.session else {
            return;
        };
        for client in session.signed_in_clients() {
            if let Err(error) = client.transport.send(channel, data.clone()) {
                tracing::debug!(%error, client = client.id, channel = channel.label(), "agent output not sent");
            }
        }
    }

    /// Sends a new host cursor shape to every signed-in client and keeps it
    /// for clients that sign in later.
    fn cursor_shape(&mut self, shape: CursorShape) {
        if let Some(session) = self.session.as_mut() {
            for client in session.clients.iter_mut().filter(|client| client.signed_in()) {
                send_cursor_shape(client, &shape);
            }
        }
        self.cursor_shape = Some(shape);
    }

    fn forward_control(&self, body: Body) {
        if let Some(session) = &self.session {
            session.broadcast(body);
        }
    }

    pub(super) fn agent_notice(&mut self, notice: AgentNotice) {
        match notice {
            AgentNotice::Started(ready) => self.agent_started(ready),
            AgentNotice::Event(event) => self.agent_event(event),
            AgentNotice::Stopped => {
                self.agent_ready = None;
                self.forward_control(error_body(
                    ErrorCode::AgentUnavailable,
                    "the host agent stopped and restarts shortly",
                ));
            }
        }
    }

    /// A new agent instance knows nothing of the session, so it gets the
    /// session's state again. At service start it also puts back a display
    /// topology that an earlier run left behind, design document 03.
    fn agent_started(&mut self, ready: AgentReady) {
        tracing::info!(
            session = ready.session_id,
            pid = ready.process_id,
            encoders = ready.encoders.len(),
            "agent ready"
        );
        self.monitors = ready.monitors.clone();
        self.agent_ready = Some(ready);
        if self.restoring.is_some() {
            self.agent.send(Command::RestoreTopology(self.paths.display_restore.to_string_lossy().into_owned()));
        }
        if !self.agent_started_before {
            self.agent_started_before = true;
            if self.session.is_none() {
                self.recover_displays();
            }
        }

        let Some(session) = self.session.as_mut().filter(|session| session.lead().is_some()) else {
            return;
        };
        let controlled = session.controller().is_some();
        self.agent.send(Command::ClipboardSettings(self.config.clipboard_settings(controlled)));
        self.agent.send(Command::LocalRestoreShortcut(LocalRestoreShortcut {
            virtual_keys: self.config.restore_shortcut.clone(),
        }));
        if session.frame_rate_limit != 0 {
            self.agent.send(Command::FrameRateLimit(session.frame_rate_limit));
        }
        if let Some(audio) = &session.audio {
            self.agent.send(Command::StartAudio(audio.clone()));
        }
        match &mut session.flow {
            Flow::StartingStreams(started) => started.clear(),
            Flow::Streaming => {}
            // The new agent instance opens the displays at the modes they have.
            Flow::ResizingDisplay => session.flow = Flow::Streaming,
            Flow::Idle => return,
            Flow::SavingTopology(..) | Flow::ApplyingTopology | Flow::ListingMonitors(_) => {
                session.flow = Flow::Idle;
                self.send_lead_error(
                    ErrorCode::AgentUnavailable,
                    "the display change was interrupted, request it again",
                );
                return;
            }
        }
        self.restart_streams();
        self.apply_pending_fit();
    }

    pub(super) fn agent_event(&mut self, event: Event) {
        match event {
            Event::Ready(_) => {}
            Event::TopologySaved(_) => self.topology_saved(),
            Event::TopologyApplied(applied) => self.topology_applied(applied),
            Event::TopologyRestored(restored) => self.topology_restored(restored),
            Event::MonitorsChanged(changed) => self.monitors_changed(changed),
            Event::StreamStarted(started) => self.stream_started(started),
            Event::Cursor(shape) => self.cursor_shape(shape),
            Event::CursorPosition(position) => self.forward(Channel::CursorPos, position.encode_to_vec()),
            Event::Clipboard(message) => self.clipboard_to_client(message),
            Event::CaptureHint(hint) => {
                self.capture_hint = Some(hint);
                self.forward_control(Body::CaptureHint(hint));
            }
            Event::LockKeys(keys) => {
                self.lock_keys = Some(keys);
                self.forward_control(Body::LockKeys(keys));
            }
            Event::AudioEndpoints(endpoints) => {
                self.forward_control(Body::AudioEndpoints(endpoints.clone()));
                self.audio_endpoints = Some(endpoints);
            }
            Event::EncoderStatistics(statistics) => self.statistics(statistics),
            Event::LocalRestoreRequested(_) => self.local_restore(),
            Event::DesktopChanged(desktop) => {
                tracing::info!(desktop = %desktop.desktop_name, secure = desktop.secure, "input desktop changed")
            }
            Event::Error(error) => self.agent_error(error),
            Event::FrameDropped(display_id) => {
                tracing::debug!(display = display_id, "the ring was full, the agent forces a keyframe")
            }
            Event::LocalInputAgeMs(age_ms) => {
                self.last_local_input = Instant::now().checked_sub(Duration::from_millis(age_ms as u64))
            }
            Event::ClientFileList(list) => self.client_files(list),
        }
    }

    /// Passes the agent's error to the clients and moves a display request
    /// that it belongs to. A lost display reaches the clients as the notice
    /// of the display status that follows.
    fn agent_error(&mut self, error: AgentError) {
        let display_error = error.code == ErrorCode::DisplayUnavailable as i32;
        let stream_error = display_error || error.code == ErrorCode::EncoderFailed as i32;
        let virtual_mode =
            self.session.as_ref().is_some_and(|session| session.mode == DisplayMode::VirtualDisplaysOnly);
        let flow = self.take_flow();
        // A virtual display that goes away before its stream starts ends
        // virtual displays only mode as it does while streaming.
        let display_lost = display_error
            && match flow {
                Some(Flow::StartingStreams(_)) => virtual_mode,
                Some(Flow::Streaming | Flow::ResizingDisplay) => true,
                _ => false,
            };
        if !display_lost {
            self.forward_control(Body::Error(ErrorReport {
                code: error.code,
                message: error.message.clone(),
                update_side: String::new(),
            }));
        }
        match flow {
            _ if display_lost => self.display_lost(error.display),
            Some(Flow::SavingTopology(..)) if display_error => {}
            Some(Flow::ApplyingTopology) if display_error => self.begin_restore(super::AfterRestore::Nothing),
            Some(Flow::StartingStreams(started)) if stream_error => self.stream_failed(error.display, started),
            Some(flow) => self.set_flow(flow),
            None => {}
        }
    }

    /// Sends the overlay's statistics for a display once a second, when the
    /// agent reports its encoder. Each client gets its own connection's
    /// figures.
    fn statistics(&mut self, statistics: EncoderStatistics) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let now = Instant::now();
        let bytes = self.media.take_video_bytes(statistics.display);
        let actual_kbps = session
            .statistics_at
            .insert(statistics.display, now)
            .map_or(0, |since| (bytes * 8 / (now - since).as_millis().max(1) as u64) as u32);
        for client in session.signed_in_clients() {
            client.send(Body::Statistics(HostStatistics {
                display: statistics.display,
                encoder_name: statistics.encoder_name.clone(),
                target_kbps: session.display_kbps,
                estimate_kbps: client.estimate_kbps,
                actual_kbps,
                frame_rate: statistics.frames,
                encode_p50_us: statistics.encode_p50_us,
                encode_p95_us: statistics.encode_p95_us,
                round_trip_us: client.path.round_trip.map_or(0, |round_trip| round_trip.as_micros() as u32),
                loss_fraction: client.path.egress_loss.unwrap_or(0.0),
            }));
        }
    }

    /// Sends an owner the end of the newest host and agent log, and audits it.
    fn send_logs(&mut self, id: ClientId) {
        let Some(client) = self.session.as_ref().and_then(|session| session.client(id)) else {
            return;
        };
        self.audit.record("logs_read", json!({ "device": client.fingerprint_hex(), "account": client.host.account() }));
        for prefix in ["arc-host.log", "arc-agent.log"] {
            match log_tail(&self.paths.logs, prefix) {
                Ok(tail) => client.send(Body::HostLog(tail)),
                Err(error) => {
                    tracing::warn!(%error, prefix, "a log could not be read");
                    client.send(error_body(
                        ErrorCode::Unspecified,
                        format!("the {prefix} file could not be read: {error}"),
                    ));
                }
            }
        }
    }

    /// Has the agent play the client's microphone into the cable it
    /// reported, or stops it.
    pub(super) fn microphone(&mut self, id: ClientId, on: bool) {
        let Some(client) = self.session.as_mut().and_then(|session| session.client_mut(id)) else {
            return;
        };
        if !on {
            if client.microphone {
                client.microphone = false;
                self.agent.send(Command::StopMicrophone(true));
                tracing::info!(client = id, "microphone off");
            }
            return;
        }
        let cable = self.audio_endpoints.as_ref().and_then(|endpoints| endpoints.microphone_cable.as_ref());
        let Some(endpoint_id) = cable.map(|cable| cable.render_id.clone()) else {
            client.send(error_body(
                ErrorCode::DeviceUnavailable,
                "this host has no virtual audio cable for the microphone",
            ));
            return;
        };
        client.microphone = true;
        self.audit.record(
            "microphone_on",
            json!({ "device": client.fingerprint_hex(), "account": client.host.account(), "endpoint": endpoint_id }),
        );
        tracing::info!(client = id, endpoint = %endpoint_id, "microphone on");
        self.agent.send(Command::StartMicrophone(StartMicrophone { endpoint_id }));
    }
}

/// How much of each log file an owner gets, which fits one data channel message.
const LOG_TAIL_BYTES: u64 = 64 * 1024;

/// Reads the end of the newest log file whose name starts with `prefix`. The
/// daily files end in the date, so the newest has the largest name.
fn log_tail(directory: &Path, prefix: &str) -> std::io::Result<HostLogTail> {
    let name = std::fs::read_dir(directory)?
        .filter_map(Result::ok)
        .map(|entry| entry.file_name().to_string_lossy().into_owned())
        .filter(|name| name.starts_with(prefix))
        .max()
        .ok_or_else(|| std::io::Error::new(std::io::ErrorKind::NotFound, format!("no {prefix} file")))?;
    let mut file = File::open(directory.join(&name))?;
    let size = file.metadata()?.len();
    let start = size.saturating_sub(LOG_TAIL_BYTES);
    file.seek(SeekFrom::Start(start))?;
    let mut text = Vec::new();
    file.read_to_end(&mut text)?;
    if start > 0 {
        let first_line = text.iter().position(|&byte| byte == b'\n').map_or(text.len(), |newline| newline + 1);
        text.drain(..first_line);
    }
    Ok(HostLogTail { name, size, text })
}

/// Cursor shapes each client keeps, design document 11.
const CLIENT_CURSOR_SHAPES: usize = 64;

/// Sends a cursor shape's pixels the first time and its hash while the
/// client still keeps the shape. The client keeps the last 64 shapes in the
/// order their pixels arrived.
fn send_cursor_shape(client: &mut Client, shape: &CursorShape) {
    let body = if client.cursor_shapes.contains(&shape.hash) {
        cursor_message::Body::ShapeHash(shape.hash)
    } else {
        if client.cursor_shapes.len() == CLIENT_CURSOR_SHAPES {
            client.cursor_shapes.pop_front();
        }
        client.cursor_shapes.push_back(shape.hash);
        cursor_message::Body::Shape(shape.clone())
    };
    let message = CursorMessage { body: Some(body) };
    if let Err(error) = client.transport.send(Channel::Cursor, message.encode_to_vec()) {
        tracing::debug!(%error, client = client.id, "cursor shape not sent");
    }
}
