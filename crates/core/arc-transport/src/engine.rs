// SPDX-License-Identifier: MPL-2.0

use std::collections::{HashMap, VecDeque};
use std::time::{Duration, Instant};

use arc_proto::channel::{Channel, Delivery};
use crossbeam_channel::{Receiver, Sender, select};
use str0m::bwe::{Bitrate, BweKind};
use str0m::change::{SdpAnswer, SdpOffer, SdpPendingOffer};
use str0m::channel::{ChannelConfig, ChannelId, Reliability};
use str0m::format::Codec;
use str0m::media::{Direction, Frequency, KeyframeRequestKind, MediaData, MediaKind, MediaTime, Mid};
use str0m::net::{Protocol, Receive};
use str0m::stats::PeerStats;
use str0m::{Candidate, Event, IceConnectionState, Input, Output, Rtc};

use crate::admission::SendBudget;
use crate::relay::{RelayOutput, Relays, StreamData};
use crate::sockets::{HostSockets, Packet};
use crate::{
    AudioPacket, CandidatePolicy, Command, MediaOffer, PathStatistics, ReceivedAudio, ReceivedVideo, Route,
    TransportConfig, TransportError, TransportEvent, VideoCodec, VideoFrame,
};

/// How often str0m reports the connection's statistics.
const STATISTICS_INTERVAL: Duration = Duration::from_secs(1);

/// Bytes the data channels may hold in str0m until the peer acknowledges
/// them, summed over all channels. The limit caps the data channel throughput
/// at about this much per round trip, 20 MB/s at 50 ms. It must exceed str0m's
/// largest message, 256 KiB, or such a message would never be accepted.
const SCTP_SEND_BUFFER: usize = 1024 * 1024;

/// Sent packets whose send time and size str0m keeps for the bandwidth
/// estimate. Feedback for a packet arrives one round trip plus the peer's
/// feedback interval after it was sent, and str0m ignores feedback for packets
/// it no longer keeps. 10,000 packets last about 1.8 s at 50 Mbps with packets
/// of 1150 bytes, enough for a 240 ms round trip at twice that rate.
const TWCC_SEND_HISTORY: usize = 10_000;

/// Sent packets each video track keeps for retransmissions, and str0m keeps
/// none for longer than 3 s. A NACK for a lost packet arrives at least one
/// round trip after it was sent. 4,000 packets last about 0.7 s at 50 Mbps
/// with packets of 1150 bytes, enough to answer a repeated NACK on a 240 ms
/// round trip.
const SEND_BUFFER_VIDEO: usize = 4_000;

/// Owner of the `Rtc` instance on the transport thread.
pub(crate) struct Engine {
    rtc: Rtc,
    sockets: HostSockets,
    relays: Relays,
    /// Data from the TCP connections of relays.
    streams: Receiver<StreamData>,
    events: Sender<TransportEvent>,
    channels: HashMap<ChannelId, Channel>,
    channel_ids: HashMap<Channel, ChannelId>,
    /// Messages of reliable channels that str0m's send buffer had no room
    /// for, in the order they were sent.
    outgoing: HashMap<Channel, VecDeque<Vec<u8>>>,
    display_mids: HashMap<u32, Mid>,
    audio_mid: Option<Mid>,
    /// Media the peer added, by the text form of its mid.
    remote_mids: HashMap<String, Mid>,
    pending_offer: Option<SdpPendingOffer>,
    budget: SendBudget,
    /// The estimate the session and the send budget work with.
    estimate: Bitrate,
    /// The peer paused every video track, so new estimates are ignored.
    video_paused: bool,
    /// Dropping it deletes the router port mapping.
    _port_mapping: Option<Sender<()>>,
}

impl Engine {
    pub fn new(
        config: &TransportConfig,
        sockets: HostSockets,
        gatherers: usize,
        port_mapping: Option<Sender<()>>,
        events: Sender<TransportEvent>,
    ) -> Result<Engine, TransportError> {
        let now = Instant::now();
        let mut rtc = Rtc::builder()
            .clear_codecs()
            .enable_h264(true)
            .enable_h265(true)
            .enable_av1(true)
            .enable_opus(true, false)
            .enable_bwe(Some(Bitrate::kbps(config.initial_bitrate_kbps as u64)))
            .set_stats_interval(Some(STATISTICS_INTERVAL))
            .set_sctp_max_buffered_amount(SCTP_SEND_BUFFER)
            .set_twcc_send_history(TWCC_SEND_HISTORY)
            .set_send_buffer_video(SEND_BUFFER_VIDEO)
            .build(now);
        // Relay only keeps the host's addresses out of the session description.
        if config.candidate_policy != CandidatePolicy::RelayOnly {
            for address in sockets.addresses() {
                let candidate = Candidate::host(address, "udp").map_err(rtc_error)?;
                rtc.add_local_candidate(candidate);
            }
        }
        let (stream_tx, streams) = crossbeam_channel::unbounded();
        Ok(Engine {
            rtc,
            sockets,
            relays: Relays::new(gatherers, stream_tx),
            streams,
            events,
            channels: HashMap::new(),
            channel_ids: HashMap::new(),
            outgoing: HashMap::new(),
            display_mids: HashMap::new(),
            audio_mid: None,
            remote_mids: HashMap::new(),
            pending_offer: None,
            budget: SendBudget::new(config.initial_bitrate_kbps, now),
            estimate: Bitrate::kbps(config.initial_bitrate_kbps as u64),
            video_paused: false,
            _port_mapping: port_mapping,
        })
    }

    pub fn run(mut self, commands: Receiver<Command>) {
        let (packet_tx, packet_rx) = crossbeam_channel::unbounded::<Packet>();
        if let Err(error) = self.sockets.start_readers(packet_tx) {
            tracing::error!(%error, "socket readers failed to start");
            let _ = self.events.send(TransportEvent::Closed);
            return;
        }
        loop {
            // Acknowledgements that arrived with the last input free room in
            // the send buffer for queued messages.
            self.flush_outgoing();
            if let Err(error) = self.relay_outputs() {
                tracing::warn!(%error, "relayed input failed");
            }
            // Every mutation is followed by a full drain, as str0m requires.
            let deadline = match self.drain() {
                Ok(deadline) => deadline,
                Err(error) => {
                    tracing::warn!(%error, "transport stopped");
                    break;
                }
            };
            if !self.rtc.is_alive() {
                tracing::warn!("the peer connection ended");
                break;
            }
            // Sending through a relay can bring a candidate.
            if self.relays.has_output() {
                continue;
            }
            let deadline = self.budget.resume_at().map_or(deadline, |resume| resume.min(deadline));
            let deadline = self.relays.deadline().map_or(deadline, |wake| wake.min(deadline));
            // A deadline that already passed means str0m has work due, such as
            // frames waiting for packetization, one per timeout. Waiting even
            // 1 ms would last a whole timer tick, 15.6 ms by default on Windows,
            // and frames would pile up in str0m's queue faster than it drains.
            let wait = deadline.saturating_duration_since(Instant::now());
            let result = select! {
                recv(commands) -> command => match command {
                    Ok(Command::Close) | Err(_) => {
                        tracing::info!("the session closed the transport");
                        break;
                    }
                    Ok(command) => self.command(command),
                },
                recv(packet_rx) -> packet => match packet {
                    Ok(packet) => self.receive(packet),
                    Err(_) => break,
                },
                recv(self.streams) -> stream => {
                    if let Ok(stream) = stream {
                        self.relays.receive_stream(stream, &self.sockets, Instant::now());
                    }
                    Ok(())
                }
                default(wait) => self.timeout(),
            };
            if let Err(error) = result {
                tracing::warn!(%error, "transport input failed");
            }
        }
        self.relays.close(&self.sockets);
        let _ = self.events.send(TransportEvent::Closed);
    }

    /// Hands candidates and relayed datagrams to str0m and the session.
    fn relay_outputs(&mut self) -> Result<(), TransportError> {
        while let Some(output) = self.relays.next_output() {
            match output {
                RelayOutput::Candidate(candidate) => {
                    if let Some(added) = self.rtc.add_local_candidate(candidate) {
                        let line = added.to_sdp_string();
                        self.emit(TransportEvent::LocalCandidate(Some(line)));
                    }
                }
                RelayOutput::Received { source, destination, data } => {
                    let contents = data.as_slice().try_into().map_err(rtc_error)?;
                    let input =
                        Input::Receive(Instant::now(), Receive { proto: Protocol::Udp, source, destination, contents });
                    self.rtc.handle_input(input).map_err(rtc_error)?;
                }
                RelayOutput::GatheringDone => self.emit(TransportEvent::LocalCandidate(None)),
            }
        }
        Ok(())
    }

    fn receive(&mut self, packet: Packet) -> Result<(), TransportError> {
        if self.relays.receive(&packet, &self.sockets, Instant::now()) {
            return Ok(());
        }
        let contents = packet.data.as_slice().try_into().map_err(rtc_error)?;
        let input = Input::Receive(
            Instant::now(),
            Receive { proto: Protocol::Udp, source: packet.source, destination: packet.destination, contents },
        );
        self.rtc.handle_input(input).map_err(rtc_error)
    }

    fn timeout(&mut self) -> Result<(), TransportError> {
        let now = Instant::now();
        if let Some(paused) = self.budget.poll(now) {
            tracing::debug!(paused, budget = ?self.budget, "capture admission");
            self.emit(TransportEvent::CaptureAdmission { paused });
        }
        self.relays.poll(&self.sockets, now);
        self.rtc.handle_input(Input::Timeout(now)).map_err(rtc_error)
    }

    fn command(&mut self, command: Command) -> Result<(), TransportError> {
        match command {
            Command::CreateChannelOffer { reply } => {
                let _ = reply.send(self.create_channel_offer());
            }
            Command::AcceptOffer { sdp, reply } => {
                let _ = reply.send(self.accept_offer(&sdp));
            }
            Command::AddMedia { displays, audio, reply } => {
                let _ = reply.send(self.add_media(&displays, audio));
            }
            Command::AcceptAnswer { sdp, reply } => {
                let _ = reply.send(self.accept_answer(&sdp));
            }
            Command::Send { channel, data } => self.send(channel, &data)?,
            Command::WriteVideo(frame) => self.write_video(frame)?,
            Command::WriteAudio(packet) => self.write_audio(packet)?,
            Command::RequestKeyframe { mid } => self.request_keyframe(&mid)?,
            Command::SetDesiredBitrate { desired_kbps } => {
                self.rtc.bwe().set_bitrate(Bitrate::ZERO, Bitrate::kbps(desired_kbps as u64));
            }
            Command::SetVideoPaused { paused } => self.set_video_paused(paused),
            Command::AddRemoteCandidate { candidate: Some(line) } => {
                let candidate = Candidate::from_sdp_string(&line).map_err(rtc_error)?;
                self.rtc.add_remote_candidate(candidate);
            }
            // str0m keeps checking the pairs it has, so the end of the peer's candidates changes nothing.
            Command::AddRemoteCandidate { candidate: None } => {}
            Command::Gathered(gathered) => self.relays.gathered(gathered, &self.sockets, Instant::now()),
            Command::Close => {}
        }
        Ok(())
    }

    fn accept_offer(&mut self, sdp: &str) -> Result<String, TransportError> {
        let offer = SdpOffer::from_sdp_string(sdp).map_err(rtc_error)?;
        let answer = self.rtc.sdp_api().accept_offer(offer).map_err(rtc_error)?;
        Ok(answer.to_sdp_string())
    }

    fn create_channel_offer(&mut self) -> Result<String, TransportError> {
        let mut change = self.rtc.sdp_api();
        for channel in Channel::ALL {
            let (ordered, reliability) = match channel.delivery() {
                Delivery::Reliable => (true, Reliability::Reliable),
                Delivery::Unreliable => (false, Reliability::MaxRetransmits { retransmits: 0 }),
            };
            change.add_channel_with_config(ChannelConfig {
                label: channel.label().to_string(),
                ordered,
                reliability,
                ..Default::default()
            });
        }
        let (offer, pending) = change.apply().ok_or_else(|| TransportError::Rtc("offer without changes".into()))?;
        self.pending_offer = Some(pending);
        Ok(offer.to_sdp_string())
    }

    fn add_media(&mut self, displays: &[u32], audio: bool) -> Result<MediaOffer, TransportError> {
        let mut change = self.rtc.sdp_api();
        let mut video_mids = Vec::new();
        for &display in displays {
            let stream = format!("display-{display}");
            let mid = change.add_media(MediaKind::Video, Direction::SendOnly, Some(stream.clone()), Some(stream), None);
            video_mids.push((display, mid));
        }
        let audio_mid = audio.then(|| {
            // Two-way, so the client's microphone travels back on the same track.
            change.add_media(
                MediaKind::Audio,
                Direction::SendRecv,
                Some("host-sound".into()),
                Some("host-sound".into()),
                None,
            )
        });
        let (offer, pending) =
            change.apply().ok_or_else(|| TransportError::Rtc("renegotiation without changes".into()))?;
        self.pending_offer = Some(pending);
        for &(display, mid) in &video_mids {
            self.display_mids.insert(display, mid);
        }
        if audio_mid.is_some() {
            self.audio_mid = audio_mid;
        }
        Ok(MediaOffer {
            sdp: offer.to_sdp_string(),
            video_mids: video_mids.into_iter().map(|(display, mid)| (display, mid.to_string())).collect(),
        })
    }

    fn accept_answer(&mut self, sdp: &str) -> Result<(), TransportError> {
        let pending = self.pending_offer.take().ok_or(TransportError::NoPendingOffer)?;
        let answer = SdpAnswer::from_sdp_string(sdp).map_err(rtc_error)?;
        self.rtc.sdp_api().accept_answer(pending, answer).map_err(rtc_error)
    }

    fn send(&mut self, channel: Channel, data: &[u8]) -> Result<(), TransportError> {
        let Some(&id) = self.channel_ids.get(&channel) else {
            tracing::debug!(?channel, "channel not open, message dropped");
            return Ok(());
        };
        let queue = self.outgoing.entry(channel).or_default();
        // A message must not overtake the ones queued before it.
        if queue.is_empty() && write_channel(&mut self.rtc, id, data)? {
            return Ok(());
        }
        match channel.delivery() {
            Delivery::Reliable => queue.push_back(data.to_vec()),
            Delivery::Unreliable => tracing::trace!(?channel, "send buffer full, message dropped"),
        }
        Ok(())
    }

    /// Writes queued messages until the send buffer is full again. Channels
    /// go in the order of [`Channel::ALL`], so control messages leave ahead of
    /// clipboard data and file chunks. A message str0m rejects is dropped.
    fn flush_outgoing(&mut self) {
        for channel in Channel::ALL {
            let (Some(queue), Some(&id)) = (self.outgoing.get_mut(&channel), self.channel_ids.get(&channel)) else {
                continue;
            };
            while let Some(data) = queue.front() {
                match write_channel(&mut self.rtc, id, data) {
                    Ok(true) => {}
                    Ok(false) => return,
                    Err(error) => tracing::warn!(%error, ?channel, "queued message dropped"),
                }
                queue.pop_front();
            }
        }
    }

    fn write_video(&mut self, frame: VideoFrame) -> Result<(), TransportError> {
        let Some(&mid) = self.display_mids.get(&frame.display) else {
            return Ok(());
        };
        let codec = match frame.codec {
            VideoCodec::H264 => Codec::H264,
            VideoCodec::Hevc => Codec::H265,
            VideoCodec::Av1 => Codec::Av1,
        };
        let Some(writer) = self.rtc.writer(mid) else {
            return Ok(());
        };
        let Some(pt) = writer.payload_params().find(|params| params.spec().codec == codec).map(|params| params.pt())
        else {
            tracing::warn!(display = frame.display, ?codec, "codec not negotiated on the track");
            return Ok(());
        };
        let now = Instant::now();
        let media_time = MediaTime::from_90khz(frame.capture_us * 9 / 100);
        let size = frame.data.len();
        writer.write(pt, now, media_time, frame.data).map_err(rtc_error)?;
        tracing::trace!(display = frame.display, size, capture_us = frame.capture_us, "video frame written");
        if let Some(paused) = self.budget.spend(size, now) {
            tracing::debug!(paused, size, budget = ?self.budget, "capture admission");
            self.emit(TransportEvent::CaptureAdmission { paused });
        }
        Ok(())
    }

    fn write_audio(&mut self, packet: AudioPacket) -> Result<(), TransportError> {
        let Some(mid) = self.audio_mid else {
            return Ok(());
        };
        let Some(writer) = self.rtc.writer(mid) else {
            return Ok(());
        };
        let Some(pt) =
            writer.payload_params().find(|params| params.spec().codec == Codec::Opus).map(|params| params.pt())
        else {
            return Ok(());
        };
        let media_time = MediaTime::new(packet.capture_us * 48 / 1000, Frequency::FORTY_EIGHT_KHZ);
        writer.write(pt, Instant::now(), media_time, packet.data).map_err(rtc_error)
    }

    fn request_keyframe(&mut self, mid: &str) -> Result<(), TransportError> {
        let Some(&mid) = self.remote_mids.get(mid) else {
            return Ok(());
        };
        let Some(mut writer) = self.rtc.writer(mid) else {
            return Ok(());
        };
        writer.request_keyframe(None, KeyframeRequestKind::Pli).map_err(rtc_error)
    }

    fn received_media(&mut self, data: MediaData) {
        let codec = match data.params.spec().codec {
            Codec::H264 => VideoCodec::H264,
            Codec::H265 => VideoCodec::Hevc,
            Codec::Av1 => VideoCodec::Av1,
            Codec::Opus => {
                self.emit(TransportEvent::Audio(ReceivedAudio { contiguous: data.contiguous, data: data.data }));
                return;
            }
            _ => return,
        };
        self.emit(TransportEvent::Video(ReceivedVideo {
            mid: data.mid.to_string(),
            codec,
            keyframe: data.is_keyframe(),
            contiguous: data.contiguous,
            capture_us: data.time.as_micros(),
            data: data.data,
        }));
    }

    /// Drains `poll_output` until str0m returns its next deadline.
    fn drain(&mut self) -> Result<Instant, TransportError> {
        loop {
            match self.rtc.poll_output().map_err(rtc_error)? {
                Output::Timeout(deadline) => return Ok(deadline),
                Output::Transmit(transmit) => {
                    let (source, destination) = (transmit.source, transmit.destination);
                    if !self.relays.send(source, destination, &transmit.contents, &self.sockets, Instant::now()) {
                        self.sockets.send(source, destination, &transmit.contents)
                    }
                }
                Output::Event(event) => self.event(event),
            }
        }
    }

    fn event(&mut self, event: Event) {
        match event {
            Event::Connected => self.emit(TransportEvent::Connected),
            Event::IceConnectionStateChange(state) => {
                tracing::info!(?state, "ICE connection state changed");
                if state == IceConnectionState::Disconnected {
                    self.emit(TransportEvent::Disconnected)
                }
            }
            Event::ChannelOpen(id, label) => match Channel::from_label(&label) {
                Some(channel) => {
                    self.channels.insert(id, channel);
                    self.channel_ids.insert(channel, id);
                    self.emit(TransportEvent::ChannelOpen(channel));
                }
                None => tracing::debug!(%label, "unknown data channel"),
            },
            Event::ChannelData(data) => {
                if let Some(&channel) = self.channels.get(&data.id) {
                    self.emit(TransportEvent::ChannelData(channel, data.data));
                }
            }
            Event::ChannelClose(id) => {
                if let Some(channel) = self.channels.remove(&id) {
                    self.channel_ids.remove(&channel);
                    self.outgoing.remove(&channel);
                    self.emit(TransportEvent::ChannelClosed(channel));
                }
            }
            Event::KeyframeRequest(request) => {
                let display =
                    self.display_mids.iter().find(|(_, mid)| **mid == request.mid).map(|(display, _)| *display);
                if let Some(display) = display {
                    self.emit(TransportEvent::KeyframeRequest { display });
                }
            }
            Event::MediaAdded(added) => {
                self.remote_mids.insert(added.mid.to_string(), added.mid);
                // The host's sound track, which the client writes its microphone to.
                if added.kind == MediaKind::Audio {
                    self.audio_mid = Some(added.mid);
                }
            }
            Event::MediaData(data) => self.received_media(data),
            Event::EgressBitrateEstimate(BweKind::Twcc { estimate, .. }) => {
                tracing::debug!(kbps = estimate.as_u64() / 1000, paused = self.video_paused, "bitrate estimate");
                if !self.video_paused {
                    self.apply_estimate(estimate);
                }
            }
            Event::PeerStats(stats) => {
                tracing::debug!(bytes_tx = stats.bytes_tx, peer_bytes_tx = stats.peer_bytes_tx, rtt = ?stats.rtt, "peer statistics");
                self.emit(TransportEvent::Path(path_statistics(stats, &self.relays)))
            }
            Event::MediaEgressStats(stats) => tracing::debug!(
                mid = %stats.mid,
                bytes = stats.bytes,
                packets = stats.packets,
                nacks = stats.nacks,
                plis = stats.plis,
                firs = stats.firs,
                loss = ?stats.loss,
                "media egress statistics"
            ),
            _ => {}
        }
    }

    /// While the peer has every video track paused, only audio feeds the
    /// estimator, and its estimate falls toward the audio rate within
    /// seconds. Resuming restarts the estimator from the estimate held over
    /// the pause, so the encoder gets its rate back with the first frame.
    /// A link that got worse in the meantime shows as rising delay, which
    /// lowers the estimate again.
    fn set_video_paused(&mut self, paused: bool) {
        if paused == self.video_paused {
            return;
        }
        self.video_paused = paused;
        if !paused {
            tracing::debug!(
                kbps = self.estimate.as_u64() / 1000,
                "video resumed, the estimator restarts from the held estimate"
            );
            self.rtc.bwe().reset(self.estimate);
            self.apply_estimate(self.estimate);
        }
    }

    fn apply_estimate(&mut self, estimate: Bitrate) {
        let kbps = (estimate.as_u64() / 1000) as u32;
        self.estimate = estimate;
        self.budget.set_rate(kbps, Instant::now());
        self.emit(TransportEvent::BitrateEstimate { kbps });
    }

    fn emit(&self, event: TransportEvent) {
        let _ = self.events.send(event);
    }
}

fn rtc_error(error: impl std::fmt::Display) -> TransportError {
    TransportError::Rtc(error.to_string())
}

/// Writes one message to an open data channel. Returns false when str0m's
/// send buffer has no room for it.
fn write_channel(rtc: &mut Rtc, id: ChannelId, data: &[u8]) -> Result<bool, TransportError> {
    let mut open = rtc.channel(id).ok_or_else(|| TransportError::Rtc(format!("data channel {id:?} is gone")))?;
    open.write(true, data).map_err(rtc_error)
}

fn path_statistics(stats: PeerStats, relays: &Relays) -> PathStatistics {
    let pair = stats.selected_candidate_pair;
    PathStatistics {
        round_trip: pair.as_ref().and_then(|pair| pair.current_round_trip_time).or(stats.rtt),
        egress_loss: stats.egress_loss_fraction,
        ingress_loss: stats.ingress_loss_fraction,
        route: pair.map(|pair| Route {
            local: pair.local.addr,
            remote: pair.remote.addr,
            protocol: pair.protocol.to_string(),
            relay: relays.leg(pair.local.addr),
        }),
    }
}
