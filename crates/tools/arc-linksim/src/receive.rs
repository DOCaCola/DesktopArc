// SPDX-License-Identifier: MPL-2.0

//! The receiver, which takes the stream like a client and reports on it.

use std::net::TcpStream;
use std::path::PathBuf;
use std::time::{Duration, Instant};

use anyhow::{Context, bail};
use arc_transport::{CandidatePolicy, ReceivedVideo, Transport, TransportConfig, TransportEvent};
use crossbeam_channel::{Receiver, at, never, select};
use serde::Serialize;

use crate::report::{Arrival, PhaseResult, Second, phase_results};
use crate::scene;
use crate::signal::{Signal, SignalLink};

/// The client's start value of the bandwidth estimate.
const INITIAL_BITRATE_KBPS: u32 = 5_000;

/// The client repeats an unanswered keyframe request after this time.
const KEYFRAME_RETRY: Duration = Duration::from_millis(500);

/// Time after the end of the scene for frames still on their way.
const GRACE: Duration = Duration::from_secs(3);

const CONNECT_TIMEOUT: Duration = Duration::from_secs(20);

#[derive(clap::Args)]
pub struct Args {
    /// The sender's signaling address as host:port.
    #[arg(long)]
    connect: String,
    /// File for the report as JSON.
    #[arg(long)]
    out: PathBuf,
    /// Name of the network profile, copied into the report.
    #[arg(long, default_value = "")]
    profile: String,
}

#[derive(Serialize)]
struct Report<'a> {
    profile: &'a str,
    scene: &'a str,
    phases: Vec<PhaseResult>,
    seconds: &'a [Second],
}

pub fn run(args: Args) -> anyhow::Result<()> {
    let link = SignalLink::new(connect(&args.connect)?)?;
    let transport = Transport::start(TransportConfig {
        ice_ports: 0..=0,
        initial_bitrate_kbps: INITIAL_BITRATE_KBPS,
        ice_servers: Vec::new(),
        candidate_policy: CandidatePolicy::All,
        proxy: None,
        port_mapping: false,
    })?;
    link.send(&Signal::Offer { sdp: transport.create_channel_offer()? })?;
    let mut video = VideoState::default();
    let sender = loop {
        let retry = video.retry.clone();
        select! {
            recv(transport.events()) -> event => match event? {
                TransportEvent::LocalCandidate(candidate) => link.send(&Signal::Candidate { candidate })?,
                TransportEvent::Video(received) => video.received(&transport, received),
                TransportEvent::Disconnected => tracing::warn!("the path to the sender was lost"),
                TransportEvent::Closed => bail!("the transport closed"),
                _ => {}
            },
            recv(retry) -> _ => video.ask_for_keyframe(&transport),
            recv(link.incoming()) -> signal => match signal.context("the sender hung up")? {
                Signal::Answer { sdp } => transport.accept_answer(sdp)?,
                Signal::Offer { sdp } => link.send(&Signal::Answer { sdp: transport.accept_offer(sdp)? })?,
                Signal::Candidate { candidate } => transport.add_remote_candidate(candidate)?,
                Signal::Finished { report } => break report,
            },
        }
    };
    let grace_end = at(Instant::now() + GRACE);
    loop {
        let retry = video.retry.clone();
        select! {
            recv(transport.events()) -> event => if let TransportEvent::Video(received) = event? {
                video.received(&transport, received);
            },
            recv(retry) -> _ => video.ask_for_keyframe(&transport),
            recv(grace_end) -> _ => break,
        }
    }

    let phases = phase_results(&sender, &video.arrivals);
    for phase in &phases {
        let screen_age = phase.screen_age_ms.as_ref().map_or((0.0, 0.0), |age| (age.mean, age.p95));
        println!(
            "{:<24} shown {:>5.1} fps, latency p50 {:>6.1} p99 {:>7.1} ms, screen age mean {:>6.1} p95 {:>7.1} ms, freezes {:>2} ({:>5.0} ms), sent {:>5.2} Mbps, target {:>6.0} kbps, paused {:>4.1} %",
            phase.name,
            phase.shown_fps,
            phase.latency_ms.p50,
            phase.latency_ms.p99,
            screen_age.0,
            screen_age.1,
            phase.freezes,
            phase.frozen_ms,
            phase.sent_mbps,
            phase.mean_target_kbps,
            phase.paused_share * 100.0,
        );
    }
    let report = Report { profile: &args.profile, scene: &sender.scene, phases, seconds: &sender.seconds };
    std::fs::write(&args.out, serde_json::to_vec_pretty(&report)?)
        .with_context(|| format!("writing {}", args.out.display()))?;
    Ok(())
}

/// Retries while the sender starts up.
fn connect(address: &str) -> anyhow::Result<TcpStream> {
    let until = Instant::now() + CONNECT_TIMEOUT;
    loop {
        match TcpStream::connect(address) {
            Ok(stream) => return Ok(stream),
            Err(error) if Instant::now() > until => return Err(error).context(format!("connecting to {address}")),
            Err(_) => std::thread::sleep(Duration::from_millis(200)),
        }
    }
}

/// The client's handling of loss: after a lost packet, frames wait for a
/// keyframe, which the client requests and repeats on a timer while none
/// comes, also when no further frame arrives on a still screen.
struct VideoState {
    /// Mid of the video track, known from the first frame.
    mid: String,
    awaiting_keyframe: bool,
    requested_at: Option<Instant>,
    /// Fires when an unanswered keyframe request is due again.
    retry: Receiver<Instant>,
    arrivals: Vec<Arrival>,
}

impl Default for VideoState {
    fn default() -> VideoState {
        VideoState {
            mid: String::new(),
            awaiting_keyframe: true,
            requested_at: None,
            retry: never(),
            arrivals: Vec::new(),
        }
    }
}

impl VideoState {
    fn received(&mut self, transport: &Transport, video: ReceivedVideo) {
        let arrived_us = crate::unix_us();
        self.mid = video.mid;
        if video.keyframe {
            self.awaiting_keyframe = false;
            self.requested_at = None;
            self.retry = never();
        } else if !video.contiguous || self.awaiting_keyframe {
            self.awaiting_keyframe = true;
            self.ask_for_keyframe(transport);
        }
        let Some(stamp) = scene::read_payload(&video.data) else {
            tracing::error!(bytes = video.data.len(), "frame without a stamp");
            return;
        };
        self.arrivals.push(Arrival {
            phase: stamp.phase,
            sent_us: stamp.sent_us,
            arrived_us,
            shown: !self.awaiting_keyframe,
        });
    }

    /// Sends a keyframe request, at most once per `KEYFRAME_RETRY`, and
    /// sets the timer that repeats it. The timer runs only while a keyframe
    /// is awaited.
    fn ask_for_keyframe(&mut self, transport: &Transport) {
        let now = Instant::now();
        if self.requested_at.is_some_and(|requested| now - requested < KEYFRAME_RETRY) {
            return;
        }
        self.requested_at = Some(now);
        self.retry = at(now + KEYFRAME_RETRY);
        if let Err(error) = transport.request_keyframe(self.mid.clone()) {
            tracing::error!(%error, "keyframe request not sent");
        }
    }
}
