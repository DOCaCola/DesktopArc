// SPDX-License-Identifier: MPL-2.0

//! arc-agent, the session agent of Windows hosts, design document 04.
//!
//! The arc-host service starts one agent in the active console session with
//! a SYSTEM token. The agent tracks the input desktop, applies the display
//! topology, captures and encodes the streamed displays, injects input,
//! captures sound, plays the client microphone into a cable, and shares the
//! clipboard. Commands arrive on one named pipe and events leave on another,
//! and encoded media goes through the shared-memory ring.

mod agent;
mod apps;
mod audio;
mod clipboard;
mod hints;
mod hook;
mod image;
mod input;
mod microphone;
mod monitors;
mod priority;
mod stream;
mod window;

use std::fs::File;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64};
use std::sync::{Arc, Mutex};

use arc_ipc_win::pipe::{self, Direction};
use arc_ipc_win::ring::RingProducer;
use arc_proto::framing::write_message;
use arc_proto::v1::agent_event::Body;
use arc_proto::v1::{AgentError, AgentEvent, ErrorCode};
use clap::Parser;
use crossbeam_channel::{Receiver, Sender};
use windows::Win32::UI::HiDpi::{DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2, SetProcessDpiAwarenessContext};

#[derive(Parser, Debug)]
#[command(
    name = "arc-agent",
    version = arc_build_info::VERSION,
    about = "DesktopArc session agent, started by the arc-host service"
)]
struct Args {
    /// Pipe on which the service sends commands.
    #[arg(long)]
    command_pipe: String,
    /// Pipe on which the agent sends events.
    #[arg(long)]
    event_pipe: String,
    /// Name suffix of the shared-memory frame ring.
    #[arg(long)]
    ring: String,
    /// Process ID of the service, checked on both pipes.
    #[arg(long)]
    service_pid: u32,
    /// Device instance ID of VDD, which marks virtual monitors in monitor lists.
    #[arg(long)]
    vdd_instance_id: Option<String>,
    /// Cisco's OpenH264 binary, when it is installed.
    #[arg(long)]
    openh264: Option<PathBuf>,
    /// Render endpoint ID that carries the client microphone, in place of a
    /// VB-CABLE the agent finds.
    #[arg(long)]
    microphone_endpoint: Option<String>,
    /// Directory for the agent's log files.
    #[arg(long)]
    log_dir: PathBuf,
}

/// Sends events to the writer thread of the event pipe.
#[derive(Clone)]
pub struct EventSender(Sender<AgentEvent>);

impl EventSender {
    pub fn send(&self, body: Body) {
        let _ = self.0.send(AgentEvent { body: Some(body) });
    }

    pub fn error(&self, code: ErrorCode, display_id: u32, message: impl Into<String>) {
        let message = message.into();
        tracing::warn!(?code, display = display_id, %message, "agent error");
        self.send(Body::Error(AgentError { stream_id: 0, code: code as i32, message, display: display_id }));
    }
}

/// State that the agent's threads share.
pub struct Shared {
    pub events: EventSender,
    pub ring: Mutex<RingProducer>,
    /// Sequence of the last pointer record the injector applied.
    pub last_pointer_sequence: AtomicU32,
    /// Time of the last pointer input from the client, for automatic game mode.
    pub last_pointer_input_us: AtomicU64,
    /// Time of the last key or text input from the client, for automatic game mode.
    pub last_key_input_us: AtomicU64,
    /// Windows stopped drawing the cursor because of touch or pen input.
    pub cursor_suppressed: AtomicBool,
    /// Virtual keys of the local restore shortcut.
    pub restore_shortcut: Mutex<Vec<u32>>,
    /// VDD's adapter path fragment, which marks virtual monitors.
    pub vdd_fragment: Mutex<Option<String>>,
    pub openh264: Option<PathBuf>,
    /// Render endpoint ID from the host settings that carries the microphone.
    pub microphone_endpoint: Option<String>,
}

fn main() -> anyhow::Result<()> {
    let args = Args::parse();
    let appender = tracing_appender::rolling::daily(&args.log_dir, "arc-agent.log");
    let (writer, _log_guard) = tracing_appender::non_blocking(appender);
    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_env("DESKTOPARC_LOG").unwrap_or_else(|_| "info".into()),
        )
        .with_writer(writer)
        .with_ansi(false)
        .init();
    log_panics();

    // Desktop Duplication, display configuration, and input injection all
    // work in physical pixels.
    unsafe { SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)? };
    arc_encode_win::startup()?;
    priority::raise_process();

    let commands = pipe::connect(&args.command_pipe, Direction::ToAgent, args.service_pid)?;
    let event_pipe = pipe::connect(&args.event_pipe, Direction::ToService, args.service_pid)?;
    let ring = RingProducer::open(&args.ring)?;
    tracing::info!(pid = std::process::id(), version = arc_build_info::VERSION, "agent connected to the service");

    let (event_tx, event_rx) = crossbeam_channel::unbounded();
    std::thread::Builder::new().name("events".into()).spawn(move || write_events(event_pipe, event_rx))?;

    let vdd_fragment = args
        .vdd_instance_id
        .map(|instance_id| arc_display_vdd::device::VddDevice { instance_id }.adapter_path_fragment());
    let shared = Arc::new(Shared {
        events: EventSender(event_tx),
        ring: Mutex::new(ring),
        last_pointer_sequence: AtomicU32::new(0),
        last_pointer_input_us: AtomicU64::new(0),
        last_key_input_us: AtomicU64::new(0),
        cursor_suppressed: AtomicBool::new(false),
        restore_shortcut: Mutex::new(Vec::new()),
        vdd_fragment: Mutex::new(vdd_fragment),
        openh264: args.openh264,
        microphone_endpoint: args.microphone_endpoint,
    });

    let mut agent = agent::Agent::start(shared)?;
    agent.send_ready();
    agent.run(commands);
    agent.stop();
    tracing::info!("agent stops");
    Ok(())
}

/// Writes events to the pipe until the pipe breaks. A broken event pipe
/// means the service is gone, so the agent exits.
fn write_events(mut pipe: File, events: Receiver<AgentEvent>) {
    for event in events {
        if let Err(error) = write_message(&mut pipe, &event) {
            tracing::error!(%error, "event pipe failed");
            std::process::exit(1);
        }
    }
}

/// Logs a panic in any thread, which the service's missing console would lose.
fn log_panics() {
    let default_hook = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |info| {
        tracing::error!(thread = std::thread::current().name().unwrap_or("unnamed"), "{info}");
        default_hook(info);
    }));
}
