// SPDX-License-Identifier: MPL-2.0

//! Display requests, design document 03.
//!
//! Host displays mode streams one physical monitor. Virtual displays only
//! mode saves the topology, writes VDD's mode catalog, turns VDD on, and has
//! the agent make the virtual monitor the only active one. Both end with the
//! agent streaming its targets and a renegotiation that adds a video track
//! for each display that has none yet.

use arc_display_vdd::device::VddDevice;
use arc_identity::PeerRole;
use arc_proto::v1::agent_command::Body as Command;
use arc_proto::v1::control_message::Body;
use arc_proto::v1::{
    ApplyTopology, ClientScreen, CodecCapability, DisplayMode, DisplayRequest, DisplayStatus, EncoderSettings,
    ErrorCode, HostMonitor, StartStream, StreamStarted, StreamTarget, StreamedDisplay, TopologyApplied,
    VirtualDisplaySizing, VirtualDisplaySpec,
};
use arc_session::bandwidth::{per_display_kbps, session_target_kbps};
use arc_session::catalog;
use arc_session::codec;
use arc_session::signaling::{ByeReason, Signal, sign_description, verify_description};
use serde_json::json;

use super::control::{MAX_VIRTUAL_HEIGHT, MAX_VIRTUAL_WIDTH, audio_kbps};
use super::{AfterRestore, Flow, HostLoop, MAX_DISPLAYS, Session};
use crate::displays;

/// Refresh rate for a virtual display when the client reports none.
const DEFAULT_REFRESH_MHZ: u32 = 60_000;

const LOCAL_RESTORE_NOTICE: &str =
    "Someone at the host turned its monitors back on, so the session shows a host monitor.";

impl HostLoop {
    /// VDD's device node when virtual displays are installed and turned on in the settings.
    pub(super) fn vdd_device(&self) -> Option<VddDevice> {
        if !self.config.virtual_displays {
            return None;
        }
        VddDevice::find().unwrap_or_else(|error| {
            tracing::warn!(%error, "VDD lookup failed");
            None
        })
    }

    pub(super) fn display_request(&mut self, request: DisplayRequest) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        if self.agent_ready.is_none() {
            self.send_error(ErrorCode::AgentUnavailable, "the host agent is not running");
            return;
        }
        let mode = DisplayMode::try_from(request.mode).unwrap_or(DisplayMode::Unspecified);
        let restoring_blocks = self.restoring.is_some() && mode != DisplayMode::HostDisplays;
        if session.flow.busy() || restoring_blocks {
            self.send_error(ErrorCode::InvalidMessage, "a display change is in progress");
            return;
        }
        session.request = Some(request.clone());
        self.restore_at = None;
        match mode {
            DisplayMode::HostDisplays => self.begin_host_displays(request),
            DisplayMode::VirtualDisplaysOnly => self.begin_virtual(&request),
            DisplayMode::HostAndVirtualDisplays | DisplayMode::Unspecified => {
                self.send_error(ErrorCode::DisplayUnavailable, "this display mode is not available on this host");
            }
        }
    }

    /// Host displays need the physical topology, so a saved topology goes back first.
    fn begin_host_displays(&mut self, request: DisplayRequest) {
        if self.paths.display_restore.exists() {
            self.begin_restore(AfterRestore::HostDisplays(request));
        } else {
            self.start_host_displays(&request);
        }
    }

    /// Streams the requested monitors, or the primary monitor when the
    /// request names none. Each monitor's position in the request becomes its
    /// display index in input records and cursor updates.
    fn start_host_displays(&mut self, request: &DisplayRequest) {
        if request.host_monitor_indexes.len() > MAX_DISPLAYS as usize {
            self.send_error(
                ErrorCode::DisplayUnavailable,
                format!("this host streams at most {MAX_DISPLAYS} displays"),
            );
            return;
        }
        // Windows duplicates each monitor once per process.
        let mut distinct = request.host_monitor_indexes.clone();
        distinct.sort_unstable();
        distinct.dedup();
        if distinct.len() < request.host_monitor_indexes.len() {
            self.send_error(ErrorCode::InvalidMessage, "the request names a monitor more than once");
            return;
        }
        let monitors: Option<Vec<&HostMonitor>> = if request.host_monitor_indexes.is_empty() {
            let primary = self.monitors.iter().find(|monitor| monitor.primary).or(self.monitors.first());
            primary.map(|monitor| vec![monitor])
        } else {
            request
                .host_monitor_indexes
                .iter()
                .map(|index| self.monitors.iter().find(|monitor| monitor.index == *index))
                .collect()
        };
        let Some(monitors) = monitors else {
            self.send_error(ErrorCode::DisplayUnavailable, "the requested monitor is not connected");
            return;
        };
        let targets = monitors
            .iter()
            .zip(0..)
            .map(|(monitor, display)| StreamTarget {
                display,
                device_name: monitor.device_name.clone(),
                width_px: monitor.width_px,
                height_px: monitor.height_px,
                is_virtual: monitor.is_virtual,
            })
            .collect();
        if let Some(session) = self.session.as_mut() {
            session.mode = DisplayMode::HostDisplays;
        }
        self.start_streams(targets);
    }

    fn begin_virtual(&mut self, request: &DisplayRequest) {
        let Some(device) = self.vdd_device() else {
            self.send_error(
                ErrorCode::DisplayUnavailable,
                "virtual displays are not installed or turned off on this host",
            );
            return;
        };
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let screens = session.host.client_hello().map(|hello| hello.screens.clone()).unwrap_or_default();
        let Some(spec) = virtual_spec(request, &screens) else {
            self.send_error(
                ErrorCode::InvalidMessage,
                "the request names no display size and the client reported no screen",
            );
            return;
        };
        session.mode = DisplayMode::VirtualDisplaysOnly;
        // Capture stops before the topology changes under it.
        self.agent.send(Command::StopStream(true));
        if self.paths.display_restore.exists() {
            // The saved topology from an earlier session still holds the physical layout.
            self.apply_virtual(spec, device);
        } else {
            session.flow = Flow::SavingTopology(spec, device);
            self.agent.send(Command::SaveTopology(self.restore_file()));
        }
    }

    /// Writes the mode catalog, turns VDD on, and has the agent apply the topology.
    fn apply_virtual(&mut self, spec: VirtualDisplaySpec, device: VddDevice) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let screens = session.host.client_hello().map(|hello| hello.screens.clone()).unwrap_or_default();
        let modes = catalog::build(&screens, std::slice::from_ref(&spec), &[]);
        if let Err(error) = displays::turn_on(&device, 1, &modes) {
            tracing::error!(%error, "VDD did not turn on");
            self.send_error(ErrorCode::DisplayUnavailable, format!("virtual displays failed to start: {error}"));
            self.begin_restore(AfterRestore::Nothing);
            return;
        }
        session.flow = Flow::ApplyingTopology;
        self.agent.send(Command::ApplyTopology(ApplyTopology {
            mode: DisplayMode::VirtualDisplaysOnly as i32,
            virtual_displays: vec![spec],
            vdd_instance_id: device.instance_id,
            restore_file: self.restore_file(),
        }));
    }

    pub(super) fn topology_saved(&mut self) {
        match self.take_flow() {
            Some(Flow::SavingTopology(spec, device)) => self.apply_virtual(spec, device),
            Some(flow) => self.set_flow(flow),
            // The session ended while the agent saved, so undo the save soon.
            None => {
                self.restore_at.get_or_insert_with(std::time::Instant::now);
            }
        }
    }

    pub(super) fn topology_applied(&mut self, applied: TopologyApplied) {
        self.monitors = applied.monitors;
        match self.take_flow() {
            Some(Flow::ApplyingTopology) => self.start_streams(applied.targets),
            Some(flow) => self.set_flow(flow),
            None => {
                self.restore_at.get_or_insert_with(std::time::Instant::now);
            }
        }
    }

    /// Has the agent put the saved topology back. VDD turns off once the
    /// agent reports the restore.
    pub(super) fn begin_restore(&mut self, after: AfterRestore) {
        if self.restoring.replace(after).is_some() {
            return;
        }
        tracing::info!("restoring the saved display topology");
        self.agent.send(Command::StopStream(true));
        self.agent.send(Command::RestoreTopology(self.restore_file()));
    }

    /// At service start, puts back what a crash or power loss left behind.
    pub(super) fn recover_displays(&mut self) {
        if self.paths.display_restore.exists() {
            tracing::info!("an earlier run left a saved topology");
            self.begin_restore(AfterRestore::Nothing);
        } else if let Err(error) = displays::turn_off_vdd() {
            tracing::warn!(%error, "VDD stays on");
        }
    }

    pub(super) fn topology_restored(&mut self, restored: bool) {
        if !restored {
            // Turning VDD off below hands the physical monitors back to
            // Windows' own configuration, so the stale file goes.
            tracing::warn!("the agent could not restore the saved topology");
            if let Err(error) = std::fs::remove_file(&self.paths.display_restore) {
                tracing::warn!(%error, "the restore file stays");
            }
        }
        if let Err(error) = displays::turn_off_vdd() {
            tracing::warn!(%error, "VDD stays on");
        }
        if let Some(AfterRestore::HostDisplays(request)) = self.restoring.take() {
            if self.session.is_some() {
                self.set_flow(Flow::ListingMonitors(request));
                self.agent.send(Command::ListMonitors(true));
            }
        }
    }

    pub(super) fn monitors_changed(&mut self, changed: TopologyApplied) {
        self.monitors = changed.monitors;
        match self.take_flow() {
            Some(Flow::ListingMonitors(request)) => self.start_host_displays(&request),
            Some(flow) => self.set_flow(flow),
            None => {}
        }
    }

    /// The local restore shortcut ends virtual displays only mode. A running
    /// session continues on the primary host monitor with a notice.
    pub(super) fn local_restore(&mut self) {
        if !self.paths.display_restore.exists() {
            return;
        }
        tracing::info!("local restore shortcut pressed");
        self.audit.record("local_restore", json!({}));
        self.restore_at = None;
        let after = match self.session.as_mut().filter(|session| session.signed_in()) {
            Some(session) => {
                session.notice = LOCAL_RESTORE_NOTICE.into();
                session.flow = Flow::Idle;
                if let Some(request) = session.request.as_mut() {
                    request.keep_after_disconnect = false;
                }
                AfterRestore::HostDisplays(DisplayRequest {
                    mode: DisplayMode::HostDisplays as i32,
                    ..Default::default()
                })
            }
            None => AfterRestore::Nothing,
        };
        self.restoring = None;
        self.begin_restore(after);
    }

    /// Starts capture and encoding of the targets with the best codec that
    /// both sides support.
    fn start_streams(&mut self, targets: Vec<StreamTarget>) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        session.targets = targets;
        let encoders = self.agent_ready.as_ref().map(|ready| ready.encoders.as_slice()).unwrap_or_default();
        match start_command(encoders, session, &self.config.openh264_path) {
            Some(command) => {
                session.flow = Flow::StartingStreams(Vec::new());
                self.agent.send(Command::StartStream(command));
            }
            None => self.send_error(ErrorCode::EncoderFailed, "the host has no encoder for a codec the client decodes"),
        }
    }

    /// Sends the session's targets to a new agent instance. The flow stays,
    /// so the stream restarts without a new negotiation.
    pub(super) fn restart_streams(&mut self) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let encoders = self.agent_ready.as_ref().map(|ready| ready.encoders.as_slice()).unwrap_or_default();
        if let Some(command) = start_command(encoders, session, &self.config.openh264_path) {
            self.agent.send(Command::StartStream(command));
        }
    }

    pub(super) fn stream_started(&mut self, started: StreamStarted) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let all_started = match &mut session.flow {
            Flow::StartingStreams(list) => {
                replace_started(list, started);
                list.len() >= session.targets.len()
            }
            Flow::Negotiating { started: list, .. } => {
                replace_started(list, started);
                false
            }
            // The agent opened the display again, for example after the
            // input desktop changed, possibly with another encoder.
            Flow::Streaming => {
                if let Some(streamed) = session.streamed.iter_mut().find(|streamed| streamed.display == started.display)
                {
                    streamed.codec = started.codec;
                    streamed.width_px = started.width_px;
                    streamed.height_px = started.height_px;
                    streamed.refresh_mhz = started.refresh_mhz;
                    streamed.encoder_name = started.encoder_name;
                }
                session.send(Body::DisplayStatus(DisplayStatus {
                    mode: session.mode as i32,
                    displays: session.streamed.clone(),
                    notice: String::new(),
                }));
                self.apply_pauses();
                false
            }
            _ => false,
        };
        if all_started {
            self.negotiate();
        }
    }

    /// A target failed to start. The others continue, and without any the request ends.
    pub(super) fn stream_failed(&mut self, display: u32, started: Vec<StreamStarted>) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        session.targets.retain(|target| target.display != display);
        if session.targets.is_empty() {
            return;
        }
        let all_started = started.len() >= session.targets.len();
        session.flow = Flow::StartingStreams(started);
        if all_started {
            self.negotiate();
        }
    }

    /// Adds video tracks for displays without one, and the sound track on
    /// the first negotiation, then sends the signed offer to the client.
    fn negotiate(&mut self) {
        let Some(Flow::StartingStreams(started)) = self.take_flow() else {
            return;
        };
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let new_displays: Vec<u32> = session
            .targets
            .iter()
            .map(|target| target.display)
            .filter(|display| !session.mids.contains_key(display))
            .collect();
        if new_displays.is_empty() && session.audio_negotiated {
            self.finish_streaming(started);
            return;
        }
        let offer = match session.transport.add_media(new_displays, !session.audio_negotiated) {
            Ok(offer) => offer,
            Err(error) => {
                self.send_error(ErrorCode::EncoderFailed, format!("media tracks could not be added: {error}"));
                return;
            }
        };
        let signature = match sign_description(&*self.key, PeerRole::Host, &offer.sdp) {
            Ok(signature) => signature,
            Err(error) => {
                self.send_error(ErrorCode::EncoderFailed, format!("the offer could not be signed: {error}"));
                return;
            }
        };
        let _ = session.signals_out.send(Signal::Offer { sdp: offer.sdp.clone(), signature });
        session.flow = Flow::Negotiating { offer, started };
    }

    /// The client's answer to a renegotiation offer. A signature that does
    /// not match the client's key ends the session.
    pub(super) fn answer(&mut self, sdp: String, signature: String) {
        let (offer, started) = match self.take_flow() {
            Some(Flow::Negotiating { offer, started }) => (offer, started),
            Some(flow) => {
                self.set_flow(flow);
                tracing::warn!("an answer arrived without an offer");
                return;
            }
            None => return,
        };
        let Some(session) = self.session.as_mut() else {
            return;
        };
        if verify_description(&session.client_key, PeerRole::Client, &sdp, &signature).is_err() {
            self.end_session(ByeReason::Error, "the answer's signature does not match the client's device key");
            return;
        }
        if let Err(error) = session.transport.accept_answer(sdp) {
            self.send_error(ErrorCode::InvalidMessage, format!("the answer was not accepted: {error}"));
            return;
        }
        session.mids.extend(offer.video_mids);
        session.audio_negotiated = true;
        self.finish_streaming(started);
    }

    /// Connects the frame ring to the transport, asks for keyframes, and
    /// tells the client which display travels on which track.
    fn finish_streaming(&mut self, started: Vec<StreamStarted>) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        self.media.attach(session.transport.media_sender());
        session.streamed = started
            .into_iter()
            .map(|started| StreamedDisplay {
                display: started.display,
                mid: session.mids.get(&started.display).cloned().unwrap_or_default(),
                codec: started.codec,
                width_px: started.width_px,
                height_px: started.height_px,
                refresh_mhz: started.refresh_mhz,
                is_virtual: session.targets.iter().any(|target| target.display == started.display && target.is_virtual),
                encoder_name: started.encoder_name,
            })
            .collect();
        session.flow = Flow::Streaming;
        for streamed in &session.streamed {
            self.agent.send(Command::RequestKeyframe(arc_proto::v1::RequestKeyframe { display: streamed.display }));
        }
        let status = DisplayStatus {
            mode: session.mode as i32,
            displays: session.streamed.clone(),
            notice: std::mem::take(&mut session.notice),
        };
        session.send(Body::DisplayStatus(status));
        self.apply_pauses();
        self.apply_bitrates();
    }

    fn restore_file(&self) -> String {
        self.paths.display_restore.to_string_lossy().into_owned()
    }
}

fn replace_started(list: &mut Vec<StreamStarted>, started: StreamStarted) {
    list.retain(|existing| existing.display != started.display);
    list.push(started);
}

/// The agent's start command for the session's targets. The codec suits
/// the widest and the tallest target, and the bitrate is each display's
/// share of the session. `None` when host and client share no codec.
fn start_command(encoders: &[CodecCapability], session: &mut Session, openh264_path: &str) -> Option<StartStream> {
    let decoders = session.host.client_hello().map(|hello| hello.codecs.as_slice()).unwrap_or_default();
    let width = session.targets.iter().map(|target| target.width_px).max()?;
    let height = session.targets.iter().map(|target| target.height_px).max()?;
    let codec = codec::choose(encoders, decoders, width, height)?;
    let session_kbps = session_target_kbps(&session.settings, session.estimate_kbps);
    session.display_kbps = per_display_kbps(session_kbps, audio_kbps(&session.settings), session.targets.len() as u32);
    Some(StartStream {
        targets: session.targets.clone(),
        encoder: Some(EncoderSettings {
            codec: codec.codec,
            bitrate_kbps: session.display_kbps,
            frame_rate_limit: session.settings.frame_rate_limit,
            quality: session.settings.quality,
            openh264_path: openh264_path.to_string(),
        }),
    })
}

/// The virtual display for a request. Matched sizing takes the client's
/// first screen, and fixed sizing takes the first requested display.
fn virtual_spec(request: &DisplayRequest, screens: &[ClientScreen]) -> Option<VirtualDisplaySpec> {
    let matched = request.sizing == VirtualDisplaySizing::Matched as i32 || request.virtual_displays.is_empty();
    let spec = if matched {
        let screen = screens.first()?;
        VirtualDisplaySpec {
            width_px: screen.width_px,
            height_px: screen.height_px,
            refresh_mhz: screen.refresh_mhz,
            scale_percent: screen.scale_percent,
            x: 0,
            y: 0,
        }
    } else {
        *request.virtual_displays.first()?
    };
    Some(VirtualDisplaySpec {
        width_px: spec.width_px.min(MAX_VIRTUAL_WIDTH) & !1,
        height_px: spec.height_px.min(MAX_VIRTUAL_HEIGHT) & !1,
        refresh_mhz: if spec.refresh_mhz == 0 { DEFAULT_REFRESH_MHZ } else { spec.refresh_mhz },
        scale_percent: spec.scale_percent.clamp(100, 300),
        x: 0,
        y: 0,
    })
}
