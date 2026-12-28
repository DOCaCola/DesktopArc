// SPDX-License-Identifier: MPL-2.0

//! The agent's command loop.

use std::collections::HashMap;
use std::fs::File;
use std::path::Path;
use std::sync::Arc;
use std::time::Duration;

use arc_display_vdd::Monitor;
use arc_display_vdd::device::VddDevice;
use arc_display_vdd::topology::{self, VirtualLayout};
use arc_proto::framing::read_message;
use arc_proto::v1::agent_command::Body as Command;
use arc_proto::v1::agent_event::Body as Event;
use arc_proto::v1::{
    AgentCommand, AgentReady, ApplyTopology, CodecCapability, DisplayMode, ErrorCode, QualityPreference,
    ResizeVirtualDisplays, StartAudio, StartMicrophone, StartStream, StreamTarget, TopologyApplied, VirtualDisplaySpec,
};
use crossbeam_channel::Sender;
use windows::Win32::System::RemoteDesktop::ProcessIdToSessionId;
use windows::Win32::System::Threading::GetCurrentProcessId;

use crate::audio::AudioCapture;
use crate::input::InputCommand;
use crate::microphone::MicrophonePlayback;
use crate::stream::{StreamCommand, StreamHandle};
use crate::window::{WindowCommand, WindowHandle};
use crate::{Shared, audio, hints, hook, input, monitors, window};

/// How long VDD's monitors may take to arrive after the service enabled the device.
const VIRTUAL_MONITOR_TIMEOUT: Duration = Duration::from_secs(10);

pub struct Agent {
    shared: Arc<Shared>,
    input: Sender<InputCommand>,
    window: WindowHandle,
    streams: HashMap<u32, StreamHandle>,
    audio: Option<AudioCapture>,
    microphone: Option<MicrophonePlayback>,
}

impl Agent {
    /// Starts the threads that run for the agent's whole life.
    pub fn start(shared: Arc<Shared>) -> anyhow::Result<Agent> {
        let input = input::start(shared.clone())?;
        let window = window::start(shared.clone())?;
        hints::start(shared.clone(), window.clone())?;
        audio::watch_endpoints(shared.clone())?;
        hook::start(shared.clone())?;
        Ok(Agent { shared, input, window, streams: HashMap::new(), audio: None, microphone: None })
    }

    pub fn send_ready(&self) {
        let monitors = monitors::current(&self.shared).unwrap_or_else(|error| {
            tracing::warn!(%error, "monitor list failed");
            Vec::new()
        });
        let encoders = self.encoder_capabilities(&monitors);
        let process_id = unsafe { GetCurrentProcessId() };
        let mut session_id = 0u32;
        if let Err(error) = unsafe { ProcessIdToSessionId(process_id, &mut session_id) } {
            tracing::warn!(%error, "session ID unknown");
        }
        self.shared.events.send(Event::Ready(AgentReady {
            session_id,
            process_id,
            monitors: monitors::to_host(&monitors),
            encoders,
            full_screen_app: String::new(),
        }));
    }

    /// Encoders on the adapter of the primary monitor. Streams probe their
    /// own adapter again when they start.
    fn encoder_capabilities(&self, monitors: &[arc_display_vdd::Monitor]) -> Vec<CodecCapability> {
        let Some(primary) = monitors.iter().find(|monitor| monitor.primary).or(monitors.first()) else {
            return Vec::new();
        };
        match arc_capture_dxgi::adapter_luid_of(&primary.device_name) {
            Ok(luid) => arc_encode_win::probe(luid, self.shared.openh264.as_deref())
                .iter()
                .map(|candidate| candidate.capability())
                .collect(),
            Err(error) => {
                tracing::warn!(%error, "no adapter for the primary monitor");
                Vec::new()
            }
        }
    }

    /// Reads commands until the service says shut down or the pipe closes.
    pub fn run(&mut self, mut commands: File) {
        loop {
            match read_message::<_, AgentCommand>(&mut commands) {
                Ok(Some(command)) => {
                    if !self.handle(command) {
                        return;
                    }
                }
                Ok(None) => {
                    tracing::info!("command pipe closed");
                    return;
                }
                Err(error) => {
                    tracing::error!(%error, "command pipe failed");
                    return;
                }
            }
        }
    }

    /// Stops capture and releases held input before the process exits.
    pub fn stop(&mut self) {
        self.stop_streams();
        self.audio = None;
        self.microphone = None;
        input::release_and_wait(&self.input);
    }

    /// Returns false when the agent shuts down.
    fn handle(&mut self, command: AgentCommand) -> bool {
        let Some(command) = command.body else {
            return true;
        };
        match command {
            Command::SaveTopology(path) => self.save_topology(&path),
            Command::ApplyTopology(apply) => self.apply_topology(apply),
            Command::ResizeVirtualDisplays(resize) => self.resize_virtual_displays(resize),
            Command::RestoreTopology(path) => self.restore_topology(&path),
            Command::StartStream(start) => self.start_stream(start),
            Command::StopStream(_) => self.stop_streams(),
            Command::SetBitrate(bitrate) => {
                self.stream_command(bitrate.display, StreamCommand::Bitrate(bitrate.bitrate_kbps))
            }
            Command::RequestKeyframe(request) => self.stream_command(request.display, StreamCommand::Keyframe),
            Command::PauseCapture(pause) => self.stream_command(pause.display, StreamCommand::Pause(pause.paused)),
            Command::FrameRateLimit(limit) => {
                for stream in self.streams.values() {
                    stream.send(StreamCommand::FrameRateLimit(limit));
                }
            }
            Command::QualityPreference(quality) => {
                let quality = QualityPreference::try_from(quality).unwrap_or(QualityPreference::Balanced);
                for stream in self.streams.values() {
                    stream.send(StreamCommand::Quality(quality));
                }
            }
            Command::Input(records) | Command::Pointer(records) => {
                self.send_input(InputCommand::Records(records.records))
            }
            Command::FocusLockKeys(keys) => self.send_input(InputCommand::CapsLock(keys.caps_lock)),
            Command::ReleaseAllInput(_) => self.send_input(InputCommand::ReleaseAll(None)),
            Command::ResetInput(_) => self.send_input(InputCommand::Reset),
            Command::StartAudio(start) => self.start_audio(start),
            Command::StopAudio(_) => self.audio = None,
            Command::StartMicrophone(start) => self.start_microphone(start),
            Command::StopMicrophone(_) => self.microphone = None,
            Command::MicrophonePacket(packet) => {
                if let Some(microphone) = &self.microphone {
                    microphone.play(packet);
                }
            }
            Command::ClipboardSettings(settings) => self.window.send(WindowCommand::Settings(settings)),
            Command::Clipboard(message) => self.window.send(WindowCommand::Remote(message)),
            Command::ClipboardFileList(list) => self.window.send(WindowCommand::FileList(list)),
            Command::LocalRestoreShortcut(shortcut) => {
                *self.shared.restore_shortcut.lock().expect("shortcut lock") = shortcut.virtual_keys;
            }
            Command::LockWorkstation(_) => {
                if let Err(error) = arc_input_win::lock_workstation() {
                    tracing::warn!(%error, "LockWorkStation failed");
                }
            }
            Command::ListMonitors(_) => self.report_monitors(),
            Command::Shutdown(_) => return false,
        }
        true
    }

    fn send_input(&self, command: InputCommand) {
        let _ = self.input.send(command);
    }

    fn stream_command(&self, display: u32, command: StreamCommand) {
        if let Some(stream) = self.streams.get(&display) {
            stream.send(command);
        }
    }

    fn save_topology(&self, path: &str) {
        match topology::save(Path::new(path)) {
            Ok(()) => self.shared.events.send(Event::TopologySaved(true)),
            Err(error) => self.shared.events.error(
                ErrorCode::DisplayUnavailable,
                0,
                format!("saving the display topology failed: {error}"),
            ),
        }
    }

    /// Virtual displays only mode. The service enabled VDD with the session's
    /// mode catalog, so the monitors arrive and get their modes, positions,
    /// and scales here.
    fn apply_topology(&self, apply: ApplyTopology) {
        if apply.mode != DisplayMode::VirtualDisplaysOnly as i32 {
            self.shared.events.error(
                ErrorCode::DisplayUnavailable,
                0,
                "only virtual displays only mode changes the topology",
            );
            return;
        }
        let fragment = VddDevice { instance_id: apply.vdd_instance_id }.adapter_path_fragment();
        *self.shared.vdd_fragment.lock().expect("VDD fragment lock") = Some(fragment.clone());
        let layouts = virtual_layouts(&apply.virtual_displays);
        let applied = topology::wait_for_virtual_targets(&fragment, layouts.len(), VIRTUAL_MONITOR_TIMEOUT)
            .and_then(|()| topology::apply_virtual_only(&fragment, &layouts));
        let monitors = match applied {
            Ok(monitors) => monitors,
            Err(error) => {
                self.shared.events.error(ErrorCode::DisplayUnavailable, 0, format!("virtual displays failed: {error}"));
                return;
            }
        };
        self.shared.events.send(Event::TopologyApplied(TopologyApplied {
            monitors: monitors::to_host(&monitors),
            targets: virtual_targets(&monitors),
            full_screen_app: String::new(),
        }));
    }

    /// Changes the running virtual monitors' modes. Each stream thread loses
    /// Desktop Duplication's access, opens its monitor again at the new size
    /// with a new encoder, and announces the size. The injector gets the new
    /// rectangles. When Windows refuses the modes, the answer lists the
    /// unchanged monitors.
    fn resize_virtual_displays(&self, resize: ResizeVirtualDisplays) {
        let Some(fragment) = self.shared.vdd_fragment.lock().expect("VDD fragment lock").clone() else {
            self.shared.events.error(ErrorCode::DisplayUnavailable, 0, "the agent knows no virtual display adapter");
            return;
        };
        if let Err(error) = topology::resize_virtual(&fragment, &virtual_layouts(&resize.virtual_displays)) {
            tracing::warn!(%error, "the virtual displays keep their modes");
        }
        let monitors = match monitors::current(&self.shared) {
            Ok(monitors) => monitors,
            Err(error) => {
                self.shared.events.error(ErrorCode::DisplayUnavailable, 0, format!("monitor list failed: {error}"));
                return;
            }
        };
        let rects = monitors
            .iter()
            .filter(|monitor| monitor.is_virtual)
            .zip(0..)
            .map(|(monitor, display)| (display, monitors::rect(monitor)))
            .collect();
        self.send_input(InputCommand::Displays(rects));
        self.shared.events.send(Event::TopologyApplied(TopologyApplied {
            monitors: monitors::to_host(&monitors),
            targets: virtual_targets(&monitors),
            full_screen_app: String::new(),
        }));
    }

    fn restore_topology(&mut self, path: &str) {
        self.stop_streams();
        match topology::restore(Path::new(path)) {
            Ok(()) => self.shared.events.send(Event::TopologyRestored(true)),
            Err(error) => {
                self.shared.events.error(
                    ErrorCode::DisplayUnavailable,
                    0,
                    format!("restoring the display topology failed: {error}"),
                );
                self.shared.events.send(Event::TopologyRestored(false));
            }
        }
    }

    fn report_monitors(&self) {
        match monitors::current(&self.shared) {
            Ok(monitors) => self.shared.events.send(Event::MonitorsChanged(TopologyApplied {
                monitors: monitors::to_host(&monitors),
                targets: Vec::new(),
                full_screen_app: String::new(),
            })),
            Err(error) => {
                self.shared.events.error(ErrorCode::DisplayUnavailable, 0, format!("monitor list failed: {error}"))
            }
        }
    }

    fn start_stream(&mut self, start: StartStream) {
        self.stop_streams();
        let monitors = match monitors::current(&self.shared) {
            Ok(monitors) => monitors,
            Err(error) => {
                self.shared.events.error(ErrorCode::DisplayUnavailable, 0, format!("monitor list failed: {error}"));
                return;
            }
        };
        let encoder = start.encoder.unwrap_or_default();
        let mut rects = Vec::new();
        for target in start.targets {
            let Some(monitor) =
                monitors.iter().find(|monitor| monitor.device_name.eq_ignore_ascii_case(&target.device_name))
            else {
                self.shared.events.error(
                    ErrorCode::DisplayUnavailable,
                    target.display,
                    format!("{} is not active", target.device_name),
                );
                continue;
            };
            rects.push((target.display as u8, monitors::rect(monitor)));
            let display = target.display;
            match StreamHandle::start(self.shared.clone(), target, &encoder, monitor.refresh_mhz, monitor.scale_percent)
            {
                Ok(stream) => {
                    self.streams.insert(display, stream);
                }
                Err(error) => self.shared.events.error(
                    ErrorCode::EncoderFailed,
                    display,
                    format!("stream thread did not start: {error}"),
                ),
            }
        }
        self.send_input(InputCommand::Displays(rects));
    }

    fn stop_streams(&mut self) {
        for (_, stream) in self.streams.drain() {
            stream.stop();
        }
    }

    fn start_audio(&mut self, start: StartAudio) {
        // Dropping the running capture stops it before the new one opens its device.
        self.audio = None;
        self.audio = Some(AudioCapture::start(self.shared.clone(), start));
    }

    fn start_microphone(&mut self, start: StartMicrophone) {
        // Dropping the running playback stops it before the new one opens its device.
        self.microphone = None;
        self.microphone = Some(MicrophonePlayback::start(start.endpoint_id));
    }
}

fn virtual_layouts(specs: &[VirtualDisplaySpec]) -> Vec<VirtualLayout> {
    specs
        .iter()
        .map(|spec| VirtualLayout {
            width: spec.width_px,
            height: spec.height_px,
            refresh_mhz: spec.refresh_mhz,
            scale_percent: spec.scale_percent,
            x: spec.x,
            y: spec.y,
        })
        .collect()
}

/// The virtual monitors as stream targets, numbered in their order.
fn virtual_targets(monitors: &[Monitor]) -> Vec<StreamTarget> {
    monitors
        .iter()
        .filter(|monitor| monitor.is_virtual)
        .zip(0..)
        .map(|(monitor, display)| StreamTarget {
            display,
            device_name: monitor.device_name.clone(),
            width_px: monitor.width,
            height_px: monitor.height,
            is_virtual: true,
        })
        .collect()
}
