// SPDX-License-Identifier: MPL-2.0

//! Display requests, design document 03.
//!
//! Host displays mode streams one physical monitor. Virtual displays only
//! mode saves the topology, writes VDD's mode catalog, turns VDD on, and has
//! the agent make the virtual monitor the only active one. Both end with the
//! agent streaming its targets. Every client that asked for the displays
//! then gets a renegotiation that adds a video track for each display that
//! has none yet on its connection. The lead client decides the displays,
//! and the other clients of a shared session get the displays that run,
//! design document 18. A window resize changes the running virtual
//! display's mode while its stream and tracks keep running.
//!
//! An app such as a game may set a virtual display's mode itself. The host
//! compares each virtual monitor's mode with the one it applied last, marks
//! a display that runs another mode in the display status, and leaves that
//! mode alone on window resizes until the host's mode runs again.

use std::collections::HashMap;

use arc_display_vdd::device::VddDevice;
use arc_identity::PeerRole;
use arc_proto::v1::agent_command::Body as Command;
use arc_proto::v1::control_message::Body;
use arc_proto::v1::{
    ApplyTopology, ClientScreen, CodecCapability, DisplayMode, DisplayRequest, DisplayStatus, EncoderSettings,
    ErrorCode, HostMonitor, RequestKeyframe, ResizeVirtualDisplays, StartStream, StreamStarted, StreamTarget,
    StreamedDisplay, TopologyApplied, VirtualDisplayAbsence, VirtualDisplaySizing, VirtualDisplaySpec,
};
use arc_session::catalog;
use arc_session::codec;
use arc_session::signaling::{ByeReason, Signal, sign_description, verify_description};
use serde_json::json;

use super::control::{MAX_VIRTUAL_HEIGHT, MAX_VIRTUAL_WIDTH, shared_display_kbps};
use super::{AfterRestore, Client, ClientId, Flow, HostLoop, MAX_DISPLAYS, Session, error_body};
use crate::displays;

/// Refresh rate for a virtual display when the client reports none.
const DEFAULT_REFRESH_MHZ: u32 = 60_000;

const LOCAL_RESTORE_NOTICE: &str =
    "Someone at the host turned its monitors back on, so the session shows a host monitor.";

const VIRTUAL_DISPLAY_REMOVED_NOTICE: &str =
    "Another program on the host removed the virtual display, so the session shows a host monitor.";

const HOST_MONITOR_REMOVED_NOTICE: &str =
    "A host monitor was turned off or disconnected, so the session shows the remaining monitors.";

/// A monitor's size and its refresh rate in whole hertz, which tells modes
/// apart that Windows reports with slightly different refresh rates.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) struct RunningMode {
    width_px: u32,
    height_px: u32,
    refresh_hz: u32,
}

impl RunningMode {
    fn new(width_px: u32, height_px: u32, refresh_mhz: u32) -> RunningMode {
        RunningMode { width_px, height_px, refresh_hz: (refresh_mhz + 500) / 1000 }
    }

    fn of(monitor: &HostMonitor) -> RunningMode {
        RunningMode::new(monitor.width_px, monitor.height_px, monitor.refresh_mhz)
    }
}

impl HostLoop {
    /// VDD's device node when virtual displays are installed and turned on
    /// in the settings, or the reason the host offers none.
    pub(super) fn vdd_device(&self) -> Result<VddDevice, VirtualDisplayAbsence> {
        if !self.config.virtual_displays {
            return Err(VirtualDisplayAbsence::TurnedOff);
        }
        match VddDevice::find() {
            Ok(Some(device)) => Ok(device),
            Ok(None) => Err(VirtualDisplayAbsence::NotInstalled),
            Err(error) => {
                tracing::warn!(%error, "VDD lookup failed");
                Err(VirtualDisplayAbsence::DriverFailed)
            }
        }
    }

    /// Display changes belong to the lead client, so their errors go to it.
    pub(super) fn send_lead_error(&self, code: ErrorCode, message: impl Into<String>) {
        if let Some(lead) = self.session.as_ref().and_then(Session::lead) {
            lead.send(error_body(code, message));
        }
    }

    pub(super) fn display_request(&mut self, id: ClientId, request: DisplayRequest) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        if session.lead().is_none_or(|lead| lead.id != id) {
            self.join_displays(id);
            return;
        }
        if self.agent_ready.is_none() {
            self.send_error(id, ErrorCode::AgentUnavailable, "the host agent is not running");
            return;
        }
        if request.fit_running_modes {
            self.fit_virtual(request);
            return;
        }
        let mode = DisplayMode::try_from(request.mode).unwrap_or(DisplayMode::Unspecified);
        if session.flow.busy() {
            self.send_error(id, ErrorCode::InvalidMessage, "a display change is in progress");
            return;
        }
        session.request = Some(request.clone());
        session.pending_fit = None;
        if let Some(client) = session.client_mut(id) {
            client.wants_video = true;
        }
        self.restore_at = None;
        match mode {
            DisplayMode::HostDisplays => self.begin_host_displays(request),
            DisplayMode::VirtualDisplaysOnly => self.begin_virtual(&request),
            DisplayMode::HostAndVirtualDisplays | DisplayMode::Unspecified => {
                self.send_error(id, ErrorCode::DisplayUnavailable, "this display mode is not available on this host");
            }
        }
    }

    /// A client other than the lead asked for the displays. It gets the
    /// displays that run, now or once the lead client's display change
    /// finished.
    fn join_displays(&mut self, id: ClientId) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let Some(client) = session.client_mut(id) else {
            return;
        };
        client.wants_video = true;
        tracing::info!(client = id, "a client joins the running displays");
        if session.flow.streams() {
            self.negotiate(id);
        }
    }

    /// The lead client's window changed size. A running virtual display
    /// takes the largest mode of the running catalog that fits, while the
    /// adapter, the stream, and its track keep running. Otherwise the display
    /// keeps its mode, and the display status tells the client the size it
    /// scales. A size that arrives during a display change waits for its end.
    fn fit_virtual(&mut self, request: DisplayRequest) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        if session.flow.busy() {
            session.pending_fit = Some(request);
            return;
        }
        session.pending_fit = None;
        let Some(specs) = self.fitted_specs(&request) else {
            self.send_display_status();
            return;
        };
        tracing::info!(displays = ?specs, "the virtual display changes its mode");
        if let Some(session) = self.session.as_mut() {
            session.request = Some(request);
            session.flow = Flow::ResizingDisplay;
        }
        self.agent.send(Command::ResizeVirtualDisplays(ResizeVirtualDisplays { virtual_displays: specs }));
    }

    /// The running catalog's mode for the request while the session streams
    /// one virtual display only, or `None` when no mode fits, the fitting
    /// mode already runs, or an app set the display's mode.
    fn fitted_specs(&self, request: &DisplayRequest) -> Option<Vec<VirtualDisplaySpec>> {
        let session = self.session.as_ref()?;
        let streams_virtual = request.mode == DisplayMode::VirtualDisplaysOnly as i32
            && session.mode == DisplayMode::VirtualDisplaysOnly
            && matches!(session.flow, Flow::Streaming)
            && self.restoring.is_none()
            && !session.streamed.iter().any(|streamed| streamed.resolution_set_by_app);
        if !streams_virtual {
            return None;
        }
        let specs = self.vdd.as_ref()?.fit(&virtual_specs(request, &self.lead_screens())?)?;
        let already_running = session.targets.len() == specs.len()
            && session.targets.iter().zip(&specs).all(|(target, spec)| {
                self.monitors.iter().any(|monitor| {
                    monitor.device_name == target.device_name
                        && RunningMode::of(monitor) == RunningMode::new(spec.width_px, spec.height_px, spec.refresh_mhz)
                })
            });
        (!already_running).then_some(specs)
    }

    /// The agent changed the virtual display's mode, or kept it when Windows
    /// refused. The stream announces the new size as it opens the display
    /// again, and a window size that arrived meanwhile applies next.
    fn display_resized(&mut self, resized: &[StreamTarget]) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        for target in &mut session.targets {
            if let Some(size) = resized.iter().find(|resized| resized.device_name == target.device_name) {
                target.width_px = size.width_px;
                target.height_px = size.height_px;
            }
        }
        session.flow = Flow::Streaming;
        self.send_display_status();
        self.apply_pending_fit();
    }

    /// Applies the window size that arrived while the displays changed.
    pub(super) fn apply_pending_fit(&mut self) {
        if let Some(request) = self.session.as_mut().and_then(|session| session.pending_fit.take()) {
            self.fit_virtual(request);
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
            self.send_lead_error(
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
            self.send_lead_error(ErrorCode::InvalidMessage, "the request names a monitor more than once");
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
            self.send_lead_error(ErrorCode::DisplayUnavailable, "the requested monitor is not connected");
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

    /// The lead client's screens, which matched virtual displays follow.
    fn lead_screens(&self) -> Vec<ClientScreen> {
        self.session
            .as_ref()
            .and_then(Session::lead)
            .and_then(|lead| lead.host.client_hello())
            .map(|hello| hello.screens.clone())
            .unwrap_or_default()
    }

    fn begin_virtual(&mut self, request: &DisplayRequest) {
        // A restore that runs, for example after the previous session, finishes first.
        if self.restoring.is_some() {
            tracing::info!("the virtual displays wait for the running restore");
            self.restoring = Some(AfterRestore::VirtualDisplays(request.clone()));
            return;
        }
        let device = match self.vdd_device() {
            Ok(device) => device,
            Err(absence) => {
                self.send_lead_error(ErrorCode::DisplayUnavailable, absence_message(absence));
                return;
            }
        };
        if request.virtual_displays.len() > MAX_DISPLAYS as usize {
            self.send_lead_error(
                ErrorCode::InvalidMessage,
                format!("this host creates at most {MAX_DISPLAYS} virtual displays"),
            );
            return;
        }
        let Some(specs) = virtual_specs(request, &self.lead_screens()) else {
            self.send_lead_error(
                ErrorCode::InvalidMessage,
                "the request names no display size and the client reported no screen",
            );
            return;
        };
        let Some(session) = self.session.as_mut() else {
            return;
        };
        session.mode = DisplayMode::VirtualDisplaysOnly;
        // Capture stops before the topology changes under it.
        self.agent.send(Command::StopStream(true));
        if self.paths.display_restore.exists() {
            // The saved topology from an earlier session still holds the physical layout.
            self.apply_virtual(specs, device);
        } else {
            session.flow = Flow::SavingTopology(specs, device);
            self.agent.send(Command::SaveTopology(self.restore_file()));
        }
    }

    /// Has the agent apply the topology. When VDD lacks a monitor or a mode
    /// for the displays or the sizes the client anticipates, the service
    /// first writes a new mode catalog and restarts VDD, which turns the
    /// physical monitors on until the agent applies the topology.
    fn apply_virtual(&mut self, specs: Vec<VirtualDisplaySpec>, device: VddDevice) {
        let anticipated = self.anticipated_specs();
        if !self.vdd.as_ref().is_some_and(|running| running.serves(&specs, &anticipated)) {
            let modes = catalog::build(&self.lead_screens(), &specs, &anticipated, &[]);
            tracing::info!(monitors = specs.len(), modes = modes.len(), "VDD restarts with a new mode catalog");
            match displays::turn_on(&device, specs.len() as u32, modes) {
                Ok(running) => self.vdd = Some(running),
                Err(error) => {
                    self.vdd = None;
                    tracing::error!(%error, "VDD did not turn on");
                    self.send_lead_error(
                        ErrorCode::DisplayUnavailable,
                        format!("virtual displays failed to start: {error}"),
                    );
                    self.begin_restore(AfterRestore::Nothing);
                    return;
                }
            }
        }
        self.set_flow(Flow::ApplyingTopology);
        self.agent.send(Command::ApplyTopology(ApplyTopology {
            mode: DisplayMode::VirtualDisplaysOnly as i32,
            virtual_displays: specs,
            vdd_instance_id: device.instance_id,
            restore_file: self.restore_file(),
        }));
    }

    /// The sizes the lead client's display request anticipates, bounded as
    /// the requested displays are.
    fn anticipated_specs(&self) -> Vec<VirtualDisplaySpec> {
        let Some(request) = self.session.as_ref().and_then(|session| session.request.as_ref()) else {
            return Vec::new();
        };
        // A size of zero or one pixel becomes zero at an even size, which no catalog holds.
        request
            .anticipated_sizes
            .iter()
            .filter(|spec| spec.width_px > 1 && spec.height_px > 1)
            .cloned()
            .map(bounded)
            .collect()
    }

    pub(super) fn topology_saved(&mut self) {
        match self.take_flow() {
            Some(Flow::SavingTopology(specs, device)) => self.apply_virtual(specs, device),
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
            Some(Flow::ApplyingTopology) => {
                self.record_applied_modes();
                self.start_streams(applied.targets);
            }
            Some(Flow::ResizingDisplay) => {
                self.record_applied_modes();
                self.display_resized(&applied.targets);
            }
            Some(flow) => self.set_flow(flow),
            None => {
                self.restore_at.get_or_insert_with(std::time::Instant::now);
            }
        }
    }

    /// Remembers the modes the virtual monitors run after the host applied
    /// them, before any display change that Windows reports afterwards, so
    /// the host's own changes never count as an app's.
    fn record_applied_modes(&mut self) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        session.applied_modes = self
            .monitors
            .iter()
            .filter(|monitor| monitor.is_virtual)
            .map(|monitor| (monitor.device_name.clone(), RunningMode::of(monitor)))
            .collect();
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
        } else {
            self.turn_off_vdd();
        }
    }

    pub(super) fn turn_off_vdd(&mut self) {
        self.vdd = None;
        if let Err(error) = displays::turn_off_vdd() {
            tracing::warn!(%error, "VDD stays on");
        }
    }

    pub(super) fn topology_restored(&mut self, restored: bool) {
        if restored {
            tracing::info!("the agent restored the saved topology");
        } else {
            // Turning VDD off below hands the physical monitors back to
            // Windows' own configuration, so the stale file goes.
            tracing::warn!("the agent could not restore the saved topology");
            if let Err(error) = std::fs::remove_file(&self.paths.display_restore) {
                tracing::warn!(%error, "the restore file stays");
            }
        }
        self.turn_off_vdd();
        match self.restoring.take() {
            Some(AfterRestore::HostDisplays(request)) if self.session.is_some() => {
                self.set_flow(Flow::ListingMonitors(request));
                self.agent.send(Command::ListMonitors(true));
            }
            Some(AfterRestore::VirtualDisplays(request)) if self.session.is_some() => self.begin_virtual(&request),
            _ => {}
        }
    }

    pub(super) fn monitors_changed(&mut self, changed: TopologyApplied) {
        self.monitors = changed.monitors;
        match self.take_flow() {
            Some(Flow::ListingMonitors(request)) => self.start_host_displays(&request),
            Some(Flow::Streaming) => {
                self.set_flow(Flow::Streaming);
                self.mark_app_modes(&changed.full_screen_app);
                self.send_display_status();
            }
            Some(flow) => self.set_flow(flow),
            None => {}
        }
    }

    /// Marks each streamed virtual display whose monitor runs another mode
    /// than the host applied, which an app such as a game set, and clears
    /// the mark once the host's mode runs again. The app's name comes from
    /// the display change that set the mark or from a later one.
    fn mark_app_modes(&mut self, full_screen_app: &str) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        for streamed in session.streamed.iter_mut().filter(|streamed| streamed.is_virtual) {
            let Some(target) = session.targets.iter().find(|target| target.display == streamed.display) else {
                continue;
            };
            let running = self.monitors.iter().find(|monitor| monitor.device_name == target.device_name);
            let set_by_app = match (running, session.applied_modes.get(&target.device_name)) {
                (Some(running), Some(applied)) => RunningMode::of(running) != *applied,
                _ => false,
            };
            if set_by_app && !streamed.resolution_set_by_app {
                tracing::info!(display = streamed.display, app = full_screen_app, "an app set the display's mode");
            } else if !set_by_app && streamed.resolution_set_by_app {
                tracing::info!(display = streamed.display, "the display runs the host's mode again");
            }
            if !set_by_app {
                streamed.resolution_app_name.clear();
            } else if !full_screen_app.is_empty() {
                streamed.resolution_app_name = full_screen_app.to_owned();
            }
            streamed.resolution_set_by_app = set_by_app;
        }
    }

    /// Tells every client that receives the displays about the host's current monitors.
    fn send_display_status(&self) {
        let Some(session) = self.session.as_ref() else {
            return;
        };
        for client in session.clients.iter().filter(|client| client.receiving) {
            client.send(Body::DisplayStatus(display_status(
                session.mode,
                &session.streamed,
                &self.monitors,
                &client.mids,
                String::new(),
            )));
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
        self.leave_virtual_displays(LOCAL_RESTORE_NOTICE);
    }

    /// Restores the saved topology. A running session continues on the
    /// primary host monitor with the notice.
    fn leave_virtual_displays(&mut self, notice: &str) {
        self.restore_at = None;
        let after = match self.session.as_mut().filter(|session| session.lead().is_some()) {
            Some(session) => {
                session.notice = notice.into();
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

    /// The agent lost a display it streams or starts. Without its virtual
    /// display the session moves to the host monitors. In host displays mode
    /// the remaining monitors start again as displays 0 to n-1, and without
    /// any the primary monitor streams. The clients learn of it from the
    /// notice in the display status.
    pub(super) fn display_lost(&mut self, display_id: u32) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        tracing::info!(display = display_id, mode = ?session.mode, "a streamed display was lost");
        if session.mode == DisplayMode::VirtualDisplaysOnly {
            self.leave_virtual_displays(VIRTUAL_DISPLAY_REMOVED_NOTICE);
            return;
        }
        session.notice = HOST_MONITOR_REMOVED_NOTICE.into();
        let host_monitor_indexes = session
            .targets
            .iter()
            .filter(|target| target.display != display_id)
            .filter_map(|target| self.monitors.iter().find(|monitor| monitor.device_name == target.device_name))
            .map(|monitor| monitor.index)
            .collect();
        self.start_host_displays(&DisplayRequest {
            mode: DisplayMode::HostDisplays as i32,
            host_monitor_indexes,
            ..Default::default()
        });
    }

    /// Starts capture and encoding of the targets with the best codec that
    /// both the host and the lead client support.
    fn start_streams(&mut self, targets: Vec<StreamTarget>) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        for target in &targets {
            tracing::info!(display = target.display, device = %target.device_name, "streaming a display");
        }
        session.targets = targets;
        let encoders = self.agent_ready.as_ref().map(|ready| ready.encoders.as_slice()).unwrap_or_default();
        match start_command(encoders, session, &self.config.openh264_path) {
            Some(command) => {
                session.flow = Flow::StartingStreams(Vec::new());
                self.agent.send(Command::StartStream(command));
            }
            None => {
                self.send_lead_error(ErrorCode::EncoderFailed, "the host has no encoder for a codec the client decodes")
            }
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
            // The agent opened the display again, for example after the
            // input desktop or its mode changed, possibly with another encoder.
            Flow::Streaming | Flow::ResizingDisplay => {
                if let Some(streamed) = session.streamed.iter_mut().find(|streamed| streamed.display == started.display)
                {
                    streamed.codec = started.codec;
                    streamed.width_px = started.width_px;
                    streamed.height_px = started.height_px;
                    streamed.refresh_mhz = started.refresh_mhz;
                    streamed.encoder_name = started.encoder_name;
                    streamed.chroma = started.chroma;
                    streamed.bit_depth = started.bit_depth;
                    streamed.hdr = started.hdr;
                }
                for client in session.clients.iter().filter(|client| client.receiving) {
                    let status =
                        display_status(session.mode, &session.streamed, &self.monitors, &client.mids, String::new());
                    client.send(Body::DisplayStatus(status));
                }
                self.apply_pauses();
                false
            }
            _ => false,
        };
        if all_started {
            self.streams_ready();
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
            self.streams_ready();
        }
    }

    /// Every target streams. Each client that asked for the displays gets
    /// them, with the notice of the display change.
    fn streams_ready(&mut self) {
        let Some(Flow::StartingStreams(started)) = self.take_flow() else {
            return;
        };
        let Some(session) = self.session.as_mut() else {
            return;
        };
        session.streamed = started
            .into_iter()
            .map(|started| StreamedDisplay {
                display: started.display,
                mid: String::new(),
                codec: started.codec,
                width_px: started.width_px,
                height_px: started.height_px,
                refresh_mhz: started.refresh_mhz,
                is_virtual: session.targets.iter().any(|target| target.display == started.display && target.is_virtual),
                monitor_index: session
                    .targets
                    .iter()
                    .find(|target| target.display == started.display)
                    .and_then(|target| self.monitors.iter().find(|monitor| monitor.device_name == target.device_name))
                    .map_or(0, |monitor| monitor.index),
                encoder_name: started.encoder_name,
                chroma: started.chroma,
                bit_depth: started.bit_depth,
                hdr: started.hdr,
                // The host just applied the modes of the displays that start.
                resolution_set_by_app: false,
                resolution_app_name: String::new(),
            })
            .collect();
        // The agent reports the displays as they start, and clients get them in display order.
        session.streamed.sort_by_key(|streamed| streamed.display);
        session.flow = Flow::Streaming;
        let notice = std::mem::take(&mut session.notice);
        let mut watchers = Vec::new();
        for client in session.clients.iter_mut().filter(|client| client.wants_video) {
            client.notice = notice.clone();
            watchers.push(client.id);
        }
        for id in watchers {
            self.negotiate(id);
        }
        self.apply_pauses();
        self.apply_bitrates();
        self.apply_pending_fit();
    }

    /// Adds video tracks for the displays without one on the client's
    /// connection, and the sound track on its first negotiation, then sends
    /// the signed offer. A client with every track gets the displays at
    /// once. The client's answer brings it back here, and an offer waits
    /// while the agent starts other displays.
    fn negotiate(&mut self, id: ClientId) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let Some(client) = session.clients.iter_mut().find(|client| client.id == id) else {
            return;
        };
        if client.offer.is_some() || !session.flow.streams() {
            return;
        }
        if !decodes_stream(client, &session.streamed) {
            client.wants_video = false;
            client
                .send(error_body(ErrorCode::EncoderFailed, "the session streams a codec this client does not decode"));
            return;
        }
        let new_displays: Vec<u32> = session
            .streamed
            .iter()
            .map(|streamed| streamed.display)
            .filter(|display| !client.mids.contains_key(display))
            .collect();
        if new_displays.is_empty() && client.audio_negotiated {
            self.client_streaming(id);
            return;
        }
        let offer = match client.transport.add_media(new_displays, !client.audio_negotiated) {
            Ok(offer) => offer,
            Err(error) => {
                client.send(error_body(ErrorCode::EncoderFailed, format!("media tracks could not be added: {error}")));
                return;
            }
        };
        let signature = match sign_description(&*self.key, PeerRole::Host, &offer.sdp) {
            Ok(signature) => signature,
            Err(error) => {
                client.send(error_body(ErrorCode::EncoderFailed, format!("the offer could not be signed: {error}")));
                return;
            }
        };
        let _ = client.signals_out.send(Signal::Offer { sdp: offer.sdp.clone(), signature });
        client.offer = Some(offer);
    }

    /// The client's answer to a renegotiation offer. A signature that does
    /// not match the client's key ends the client's connection.
    pub(super) fn answer(&mut self, id: ClientId, sdp: String, signature: String) {
        let Some(client) = self.session.as_mut().and_then(|session| session.client_mut(id)) else {
            return;
        };
        let Some(offer) = client.offer.take() else {
            tracing::warn!(client = id, "an answer arrived without an offer");
            return;
        };
        if verify_description(&client.client_key, PeerRole::Client, &sdp, &signature).is_err() {
            self.end_client(id, ByeReason::Error, "the answer's signature does not match the client's device key");
            return;
        }
        if let Err(error) = client.transport.accept_answer(sdp) {
            client.send(error_body(ErrorCode::InvalidMessage, format!("the answer was not accepted: {error}")));
            return;
        }
        client.mids.extend(offer.video_mids);
        client.audio_negotiated = true;
        self.negotiate(id);
    }

    /// Connects the client's transport to the stream, asks for keyframes,
    /// and tells the client which display travels on which of its tracks.
    fn client_streaming(&mut self, id: ClientId) {
        let Some(session) = self.session.as_mut() else {
            return;
        };
        let Some(client) = session.clients.iter_mut().find(|client| client.id == id) else {
            return;
        };
        self.media.attach(id, client.transport.media_sender(), client.settings.audio_enabled);
        client.receiving = true;
        for streamed in &session.streamed {
            self.agent.send(Command::RequestKeyframe(RequestKeyframe { display: streamed.display }));
        }
        let notice = std::mem::take(&mut client.notice);
        client.send(Body::DisplayStatus(display_status(
            session.mode,
            &session.streamed,
            &self.monitors,
            &client.mids,
            notice,
        )));
        tracing::info!(client = id, displays = session.streamed.len(), "the client gets the stream");
        self.apply_pauses();
    }

    fn restore_file(&self) -> String {
        self.paths.display_restore.to_string_lossy().into_owned()
    }
}

fn absence_message(absence: VirtualDisplayAbsence) -> &'static str {
    match absence {
        VirtualDisplayAbsence::NotInstalled => "virtual displays are not installed on this host",
        VirtualDisplayAbsence::TurnedOff => "virtual displays are turned off in the host settings",
        VirtualDisplayAbsence::DriverFailed => "the virtual display driver did not answer on this host",
        VirtualDisplayAbsence::Unspecified => unreachable!("vdd_device names a reason for every absence"),
    }
}

fn replace_started(list: &mut Vec<StreamStarted>, started: StreamStarted) {
    list.retain(|existing| existing.display != started.display);
    list.push(started);
}

/// The client decodes the codec and color format of every streamed display.
fn decodes_stream(client: &Client, streamed: &[StreamedDisplay]) -> bool {
    let decoders = client.host.client_hello().map(|hello| hello.codecs.as_slice()).unwrap_or_default();
    streamed.iter().all(|display| {
        decoders.iter().any(|decoder| {
            decoder.codec == display.codec && decoder.chroma == display.chroma && decoder.bit_depth == display.bit_depth
        })
    })
}

/// The streamed displays with the client's own track mids, and the host's monitors.
fn display_status(
    mode: DisplayMode,
    streamed: &[StreamedDisplay],
    monitors: &[HostMonitor],
    mids: &HashMap<u32, String>,
    notice: String,
) -> DisplayStatus {
    let displays = streamed
        .iter()
        .map(|display| StreamedDisplay {
            mid: mids.get(&display.display).cloned().unwrap_or_default(),
            ..display.clone()
        })
        .collect();
    DisplayStatus { mode: mode as i32, displays, notice, monitors: monitors.to_vec(), stream_id: 0 }
}

/// The agent's start command for the session's targets. The codec suits
/// the lead client and the widest and the tallest target, and the bitrate
/// is each display's share of the session. `None` when host and lead client
/// share no codec.
fn start_command(encoders: &[CodecCapability], session: &mut Session, openh264_path: &str) -> Option<StartStream> {
    let lead = &session.lead()?.host;
    let decoders = lead.client_hello().map(|hello| hello.codecs.as_slice()).unwrap_or_default();
    let preferred = lead.preferred_codec();
    let width = session.targets.iter().map(|target| target.width_px).max()?;
    let height = session.targets.iter().map(|target| target.height_px).max()?;
    let codec = codec::choose(encoders, decoders, preferred, width, height)?;
    session.display_kbps = shared_display_kbps(session)?;
    Some(StartStream {
        stream_id: 0,
        targets: session.targets.clone(),
        encoder: Some(EncoderSettings {
            codec: codec.codec,
            bitrate_kbps: session.display_kbps,
            frame_rate_limit: session.frame_rate_limit,
            quality: session.quality,
            openh264_path: openh264_path.to_string(),
            chroma: codec.chroma,
            bit_depth: codec.bit_depth,
        }),
    })
}

/// The virtual displays of a request. Matched sizing makes one display like
/// the client's first screen, and fixed sizing takes the request's displays
/// with their positions, the first of which becomes primary.
fn virtual_specs(request: &DisplayRequest, screens: &[ClientScreen]) -> Option<Vec<VirtualDisplaySpec>> {
    let matched = request.sizing == VirtualDisplaySizing::Matched as i32 || request.virtual_displays.is_empty();
    let specs = if matched {
        let screen = screens.first()?;
        vec![VirtualDisplaySpec {
            width_px: screen.width_px,
            height_px: screen.height_px,
            refresh_mhz: screen.refresh_mhz,
            scale_percent: screen.scale_percent,
            x: 0,
            y: 0,
        }]
    } else {
        request.virtual_displays.clone()
    };
    Some(specs.into_iter().map(bounded).collect())
}

/// A virtual display within the host's limits, at an even size and with a
/// refresh rate.
fn bounded(spec: VirtualDisplaySpec) -> VirtualDisplaySpec {
    VirtualDisplaySpec {
        width_px: spec.width_px.min(MAX_VIRTUAL_WIDTH) & !1,
        height_px: spec.height_px.min(MAX_VIRTUAL_HEIGHT) & !1,
        refresh_mhz: if spec.refresh_mhz == 0 { DEFAULT_REFRESH_MHZ } else { spec.refresh_mhz },
        scale_percent: spec.scale_percent.clamp(100, 300),
        ..spec
    }
}
