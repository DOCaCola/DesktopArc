// SPDX-License-Identifier: MPL-2.0

//! The sender, which streams a scene like a host.

use std::net::{SocketAddr, TcpListener};
use std::time::{Duration, Instant};

use anyhow::{Context, bail};
use arc_proto::v1::StreamSettings;
use arc_session::bandwidth::{desired_kbps, per_display_kbps, session_target_kbps};
use arc_transport::{
    CandidatePolicy, PathStatistics, Transport, TransportConfig, TransportEvent, VideoCodec, VideoFrame,
};
use crossbeam_channel::select;

use crate::report::{Second, SenderPhase, SenderReport};
use crate::scene::{self, Encoder, FRAME_RATE, FrameKind, Phase};
use crate::signal::{Signal, SignalLink};

/// The host's start value of the bandwidth estimate.
const INITIAL_BITRATE_KBPS: u32 = 5_000;

const DISPLAY: u32 = 0;

/// How long the sender keeps the connection after the scene, so the
/// receiver gets frames still on their way.
const LINGER: Duration = Duration::from_secs(5);

#[derive(clap::Args)]
pub struct Args {
    /// Address for the receiver's signaling connection.
    #[arg(long, default_value = "0.0.0.0:7000")]
    listen: SocketAddr,
    /// standard, scroll, or video.
    #[arg(long, default_value = "standard")]
    scene: String,
    /// Seed of the frame size variation.
    #[arg(long, default_value_t = 1)]
    seed: u64,
}

pub fn run(args: Args) -> anyhow::Result<()> {
    let phases = scene::scene(&args.scene)?;
    let listener = TcpListener::bind(args.listen).with_context(|| format!("listening on {}", args.listen))?;
    tracing::info!(listen = %args.listen, "waiting for the receiver");
    let (stream, peer) = listener.accept()?;
    tracing::info!(%peer, "receiver connected");
    let link = SignalLink::new(stream)?;
    let Signal::Offer { sdp } = link.incoming().recv()? else {
        bail!("the receiver starts with an offer");
    };
    let transport = Transport::start(TransportConfig {
        ice_ports: 0..=0,
        initial_bitrate_kbps: INITIAL_BITRATE_KBPS,
        ice_servers: Vec::new(),
        candidate_policy: CandidatePolicy::All,
        proxy: None,
        port_mapping: false,
    })?;
    link.send(&Signal::Answer { sdp: transport.accept_offer(sdp)? })?;
    negotiate_video(&transport, &link)?;
    let settings = StreamSettings::default();
    transport.set_desired_bitrate(desired_kbps(&settings))?;

    let mut stream = Stream::new(&transport, &link, settings, args.seed);
    let report = stream.play(&args.scene, &phases)?;
    link.send(&Signal::Finished { report })?;
    stream.linger();
    Ok(())
}

/// Adds the video track once the receiver's data channels are open, as the
/// host does after the sign-in.
fn negotiate_video(transport: &Transport, link: &SignalLink) -> anyhow::Result<()> {
    let mut offered = false;
    loop {
        select! {
            recv(transport.events()) -> event => match event? {
                TransportEvent::LocalCandidate(candidate) => link.send(&Signal::Candidate { candidate })?,
                TransportEvent::ChannelOpen(_) if !offered => {
                    let offer = transport.add_media(vec![DISPLAY], false)?;
                    link.send(&Signal::Offer { sdp: offer.sdp })?;
                    offered = true;
                }
                TransportEvent::Closed => bail!("the transport closed before the video track was added"),
                _ => {}
            },
            recv(link.incoming()) -> signal => match signal? {
                Signal::Candidate { candidate } => transport.add_remote_candidate(candidate)?,
                Signal::Answer { sdp } => {
                    transport.accept_answer(sdp)?;
                    return Ok(());
                }
                other => bail!("unexpected signal {other:?}"),
            },
        }
    }
}

struct Stream<'a> {
    transport: &'a Transport,
    link: &'a SignalLink,
    settings: StreamSettings,
    encoder: Encoder,
    estimate_kbps: u32,
    target_kbps: u32,
    paused: bool,
    path: PathStatistics,
    phases: Vec<SenderPhase>,
    seconds: Vec<Second>,
    second: Second,
    frame: u32,
}

impl<'a> Stream<'a> {
    fn new(transport: &'a Transport, link: &'a SignalLink, settings: StreamSettings, seed: u64) -> Stream<'a> {
        let target_kbps = target(&settings, INITIAL_BITRATE_KBPS);
        Stream {
            transport,
            link,
            settings,
            encoder: Encoder::new(seed),
            estimate_kbps: INITIAL_BITRATE_KBPS,
            target_kbps,
            paused: false,
            path: PathStatistics::default(),
            phases: Vec::new(),
            seconds: Vec::new(),
            second: empty_second(0),
            frame: 0,
        }
    }

    /// Captures at the frame rate through all phases.
    fn play(&mut self, scene: &str, phases: &[Phase]) -> anyhow::Result<SenderReport> {
        let start = Instant::now();
        let start_us = crate::unix_us();
        let tick_length = Duration::from_secs_f64(1.0 / FRAME_RATE);
        let mut phase_end = Duration::ZERO;
        let mut tick = 0u32;
        for (index, phase) in phases.iter().enumerate() {
            tracing::info!(phase = %phase.name, "phase starts");
            self.phases.push(SenderPhase {
                name: phase.name.clone(),
                activity: Some(phase.activity),
                start_us: start_us + phase_end.as_micros() as u64,
                ..SenderPhase::default()
            });
            phase_end += phase.duration;
            while tick_length * tick < phase_end {
                let due = start + tick_length * tick;
                self.handle_events_until(due)?;
                let elapsed = due - start;
                if elapsed.as_secs() as u32 > self.second.second {
                    self.finish_second(elapsed.as_secs() as u32);
                }
                self.capture(index, phase, tick.into(), elapsed);
                tick += 1;
            }
            self.phases[index].end_us = start_us + phase_end.as_micros() as u64;
        }
        self.finish_second(self.second.second + 1);
        Ok(SenderReport {
            scene: scene.to_string(),
            phases: std::mem::take(&mut self.phases),
            seconds: std::mem::take(&mut self.seconds),
        })
    }

    fn capture(&mut self, index: usize, phase: &Phase, tick: u64, elapsed: Duration) {
        let tick_ms = 1000.0 / FRAME_RATE;
        if self.paused {
            self.encoder.skip(phase.activity, tick);
            self.phases[index].paused_ms += tick_ms;
            self.second.paused_ms += tick_ms;
            return;
        }
        let Some((kind, bytes)) = self.encoder.encode(phase.activity, tick, self.target_kbps, Instant::now()) else {
            return;
        };
        let keyframe = kind == FrameKind::Keyframe;
        let data = scene::payload(self.frame, index, crate::unix_us(), bytes, keyframe);
        let frame =
            VideoFrame { display: DISPLAY, codec: VideoCodec::H264, capture_us: elapsed.as_micros() as u64, data };
        if let Err(error) = self.transport.media_sender().write_video(frame) {
            tracing::error!(%error, "frame not written");
            return;
        }
        self.frame += 1;
        let totals = &mut self.phases[index];
        totals.frames += 1;
        totals.bytes += bytes as u64;
        totals.keyframes += keyframe as u32;
        totals.largest_frame = totals.largest_frame.max(bytes);
        self.second.frames += 1;
        self.second.kbps += (bytes * 8 / 1000) as u32;
        tracing::debug!(frame = self.frame, ?kind, bytes, target_kbps = self.target_kbps, "frame written");
    }

    fn handle_events_until(&mut self, due: Instant) -> anyhow::Result<()> {
        loop {
            let timeout = due.saturating_duration_since(Instant::now());
            select! {
                recv(self.transport.events()) -> event => self.transport_event(event?)?,
                recv(self.link.incoming()) -> signal => match signal? {
                    Signal::Candidate { candidate } => self.transport.add_remote_candidate(candidate)?,
                    other => bail!("unexpected signal {other:?}"),
                },
                default(timeout) => return Ok(()),
            }
        }
    }

    fn transport_event(&mut self, event: TransportEvent) -> anyhow::Result<()> {
        match event {
            TransportEvent::LocalCandidate(candidate) => self.link.send(&Signal::Candidate { candidate })?,
            TransportEvent::BitrateEstimate { kbps } => {
                self.estimate_kbps = kbps;
                self.target_kbps = target(&self.settings, kbps);
            }
            TransportEvent::CaptureAdmission { paused } => self.paused = paused,
            TransportEvent::KeyframeRequest { .. } => {
                self.encoder.request_keyframe();
                if let Some(phase) = self.phases.last_mut() {
                    phase.keyframe_requests += 1;
                }
            }
            TransportEvent::Path(path) => self.path = path,
            TransportEvent::Disconnected => tracing::warn!("the path to the receiver was lost"),
            TransportEvent::Closed => bail!("the transport closed"),
            _ => {}
        }
        Ok(())
    }

    fn finish_second(&mut self, next: u32) {
        let mut second = std::mem::replace(&mut self.second, empty_second(next));
        second.estimate_kbps = self.estimate_kbps;
        second.target_kbps = self.target_kbps;
        second.round_trip_ms = self.path.round_trip.map(|rtt| rtt.as_secs_f64() * 1000.0);
        second.egress_loss = self.path.egress_loss;
        tracing::info!(
            second = second.second,
            estimate_kbps = second.estimate_kbps,
            target_kbps = second.target_kbps,
            sent_kbps = second.kbps,
            frames = second.frames,
            paused_ms = second.paused_ms,
            "second"
        );
        self.seconds.push(second);
    }

    /// Keeps the connection until the receiver hangs up.
    fn linger(&mut self) {
        let until = Instant::now() + LINGER;
        while Instant::now() < until {
            select! {
                recv(self.transport.events()) -> event => if event.is_err() { return },
                recv(self.link.incoming()) -> signal => if signal.is_err() { return },
                default(until.saturating_duration_since(Instant::now())) => return,
            }
        }
    }
}

/// The encoder target of a host with one display and this one client.
fn target(settings: &StreamSettings, estimate_kbps: u32) -> u32 {
    per_display_kbps(session_target_kbps(settings, estimate_kbps), 0, 1)
}

fn empty_second(second: u32) -> Second {
    Second {
        second,
        estimate_kbps: 0,
        target_kbps: 0,
        frames: 0,
        kbps: 0,
        paused_ms: 0.0,
        round_trip_ms: None,
        egress_loss: None,
    }
}
