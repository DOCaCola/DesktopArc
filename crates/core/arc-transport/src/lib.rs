// SPDX-License-Identifier: MPL-2.0

//! The WebRTC peer connection of a session, design documents 02, 04, and 05.
//!
//! str0m performs no I/O, so this crate binds the UDP sockets, gathers host,
//! server-reflexive, port-mapped, and relayed candidates, and runs str0m on its own
//! thread. The thread follows str0m's rule that every mutation is followed by
//! draining `poll_output` until it returns a timeout. Callers talk to the
//! thread through [`Transport`].
//!
//! Hosts answer the client's first offer and add media tracks in a
//! renegotiation. Clients create the first offer with every data channel,
//! answer the renegotiation, and receive the video.

mod admission;
mod engine;
mod portmap;
pub mod proxy;
mod relay;
mod sockets;

use std::net::SocketAddr;
use std::ops::RangeInclusive;
use std::sync::Arc;
use std::thread::JoinHandle;
use std::time::Duration;

use arc_proto::channel::Channel;
use crossbeam_channel::{Receiver, Sender};

pub use admission::SendBudget;

/// The log filter for programs that run a transport, when `DESKTOPARC_LOG`
/// is unset. The TURN client logs every poll of an allocation at the info
/// level, about every 30 ms, so its messages start at warnings.
pub const DEFAULT_LOG_FILTER: &str = "info,turn_client_proto=warn";

#[derive(Debug, thiserror::Error)]
pub enum TransportError {
    #[error("no usable local address for ICE")]
    NoAddress,
    #[error("socket failed: {0}")]
    Io(#[from] std::io::Error),
    #[error("WebRTC failed: {0}")]
    Rtc(String),
    #[error("no renegotiation is pending")]
    NoPendingOffer,
    #[error("the transport has stopped")]
    Stopped,
    #[error("{0} is no STUN or TURN server address")]
    InvalidServer(String),
    #[error("{0} is no HTTP proxy address")]
    InvalidProxy(String),
}

/// Video codecs the transport packetizes.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum VideoCodec {
    H264,
    Hevc,
    /// Temporal units of OBUs that carry their sizes, the low overhead
    /// bitstream format.
    Av1,
}

#[derive(Clone, Debug)]
pub struct TransportConfig {
    /// UDP ports for the ICE sockets, 40401 to 40499 by default on hosts.
    /// Clients pass `0..=0` for ports the system picks.
    pub ice_ports: RangeInclusive<u16>,
    /// Start value of the bandwidth estimate.
    pub initial_bitrate_kbps: u32,
    /// STUN and TURN servers that the broker named, design document 19.
    /// Direct-mode sessions pass none and offer their host candidates only.
    pub ice_servers: Vec<IceServer>,
    pub candidate_policy: CandidatePolicy,
    /// HTTP proxy such as `http://user:password@proxy.example.com:8080` for
    /// TURN over TCP and TLS. UDP never goes through it.
    pub proxy: Option<String>,
    /// Ask the router for a UDP mapping of the ICE socket through PCP,
    /// NAT-PMP, or UPnP IGD and offer the mapped address, design document 05.
    /// Hosts of brokered sessions turn it on. Relay only leaves it out.
    pub port_mapping: bool,
}

/// A STUN or TURN server, design document 19.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct IceServer {
    /// `stun:`, `turn:`, or `turns:` address after RFC 7064 and RFC 7065,
    /// such as `turn:turn.example.com:3478?transport=udp`.
    pub url: String,
    /// TURN credentials, empty for STUN servers.
    pub username: String,
    pub credential: String,
}

/// The local candidates a session offers, after the connection modes of
/// design document 19.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum CandidatePolicy {
    /// Host, server-reflexive, port-mapped, and relayed candidates.
    #[default]
    All,
    /// Host, server-reflexive, and port-mapped candidates.
    DirectOnly,
    /// Relayed candidates.
    RelayOnly,
}

/// One encoded access unit in Annex B, or one AV1 temporal unit.
#[derive(Debug)]
pub struct VideoFrame {
    pub display: u32,
    pub codec: VideoCodec,
    pub capture_us: u64,
    pub data: Vec<u8>,
}

/// One 10 ms Opus packet.
#[derive(Debug)]
pub struct AudioPacket {
    pub capture_us: u64,
    pub data: Vec<u8>,
}

/// Offer of a renegotiation that adds media tracks.
#[derive(Clone, Debug)]
pub struct MediaOffer {
    pub sdp: String,
    /// Video track mid per display index.
    pub video_mids: Vec<(u32, String)>,
}

/// One video access unit the client received, in Annex B, or one AV1 temporal unit.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ReceivedVideo {
    /// Mid of the track, which the host maps to a display in its display status.
    pub mid: String,
    pub codec: VideoCodec,
    pub keyframe: bool,
    /// False when packets were lost since the previous access unit, so the
    /// decoder needs a keyframe.
    pub contiguous: bool,
    /// Host capture time in microseconds, carried as the RTP media time.
    pub capture_us: u64,
    pub data: Arc<[u8]>,
}

/// One Opus packet, host sound on clients and the client microphone on hosts.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ReceivedAudio {
    /// False when packets were lost since the previous one.
    pub contiguous: bool,
    pub data: Arc<[u8]>,
}

pub(crate) enum Command {
    CreateChannelOffer {
        reply: Sender<Result<String, TransportError>>,
    },
    AcceptOffer {
        sdp: String,
        reply: Sender<Result<String, TransportError>>,
    },
    AddMedia {
        displays: Vec<u32>,
        audio: bool,
        reply: Sender<Result<MediaOffer, TransportError>>,
    },
    AcceptAnswer {
        sdp: String,
        reply: Sender<Result<(), TransportError>>,
    },
    Send {
        channel: Channel,
        data: Vec<u8>,
    },
    WriteVideo(VideoFrame),
    WriteAudio(AudioPacket),
    RequestKeyframe {
        mid: String,
    },
    SetDesiredBitrate {
        desired_kbps: u32,
    },
    SetVideoPaused {
        paused: bool,
    },
    AddRemoteCandidate {
        candidate: Option<String>,
    },
    /// A server the gatherer resolved or connected to.
    Gathered(relay::Gathered),
    Close,
}

/// What the transport reports to the session.
#[derive(Clone, Debug, PartialEq)]
pub enum TransportEvent {
    /// A candidate found after the session description, as an SDP
    /// `candidate:` attribute value, for the signaling to trickle. None marks
    /// the end of gathering.
    LocalCandidate(Option<String>),
    Connected,
    /// ICE lost the path to the peer.
    Disconnected,
    ChannelOpen(Channel),
    ChannelData(Channel, Vec<u8>),
    ChannelClosed(Channel),
    /// The client sent a PLI or FIR for a display's track.
    KeyframeRequest {
        display: u32,
    },
    /// A video access unit arrived, on clients.
    Video(ReceivedVideo),
    /// An Opus packet arrived, host sound on clients and the microphone on hosts.
    Audio(ReceivedAudio),
    /// New estimate from transport-wide congestion control.
    BitrateEstimate {
        kbps: u32,
    },
    /// The send budget ran out or recovered, so capture pauses or resumes.
    CaptureAdmission {
        paused: bool,
    },
    /// The connection's round trip, loss, and path, once a second.
    Path(PathStatistics),
    /// The run loop ended.
    Closed,
}

/// Quality and route of the peer connection, from str0m's statistics.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct PathStatistics {
    /// Round trip of the ICE checks on the selected pair, or of the
    /// transport-wide congestion control feedback when ICE has none yet.
    pub round_trip: Option<Duration>,
    /// Share of the packets this side sent that the peer reported lost.
    pub egress_loss: Option<f32>,
    /// Share of the packets the peer sent that never arrived here.
    pub ingress_loss: Option<f32>,
    /// The selected candidate pair, once ICE chose one.
    pub route: Option<Route>,
}

/// The addresses the media flows between.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Route {
    pub local: SocketAddr,
    pub remote: SocketAddr,
    /// "udp", "tcp", "ssltcp", or "tls".
    pub protocol: String,
    /// The TURN server that relays this side's media, when the local
    /// candidate is a relayed address.
    pub relay: Option<RelayLeg>,
}

/// How this side reaches the TURN server that relays its media.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RelayLeg {
    /// The server's URL as configured, such as "turn:turn.example.com:3478".
    pub server: String,
    /// "udp", "tcp", or "tls".
    pub protocol: &'static str,
}

/// Handle to the transport thread of one session.
pub struct Transport {
    commands: Sender<Command>,
    events: Receiver<TransportEvent>,
    local_addresses: Vec<SocketAddr>,
    thread: Option<JoinHandle<()>>,
}

/// Sender for media from other threads, such as the frame ring reader.
#[derive(Clone)]
pub struct MediaSender {
    commands: Sender<Command>,
}

impl MediaSender {
    pub fn write_video(&self, frame: VideoFrame) -> Result<(), TransportError> {
        self.commands.send(Command::WriteVideo(frame)).map_err(|_| TransportError::Stopped)
    }

    pub fn write_audio(&self, packet: AudioPacket) -> Result<(), TransportError> {
        self.commands.send(Command::WriteAudio(packet)).map_err(|_| TransportError::Stopped)
    }

    /// Sends a data channel message after the media written before it, as
    /// the sound layout ahead of the first packet in that layout.
    pub fn send(&self, channel: Channel, data: Vec<u8>) -> Result<(), TransportError> {
        self.commands.send(Command::Send { channel, data }).map_err(|_| TransportError::Stopped)
    }
}

impl Transport {
    /// Binds the ICE sockets and starts the run loop.
    pub fn start(config: TransportConfig) -> Result<Transport, TransportError> {
        let sockets = sockets::bind_host_sockets(&config.ice_ports)?;
        let local_addresses = sockets.addresses();
        tracing::info!(?local_addresses, "ICE sockets bound");
        let (command_tx, command_rx) = crossbeam_channel::unbounded();
        let (event_tx, event_rx) = crossbeam_channel::unbounded();
        let servers = relay::start_gathering(&config, &command_tx)?;
        let port_mapping = (config.port_mapping && config.candidate_policy != CandidatePolicy::RelayOnly)
            .then(|| portmap::start(&local_addresses, &command_tx))
            .transpose()?;
        let gatherers = servers + usize::from(port_mapping.is_some());
        let engine = engine::Engine::new(&config, sockets, gatherers, port_mapping, event_tx)?;
        let thread = std::thread::Builder::new().name("arc-transport".into()).spawn(move || engine.run(command_rx))?;
        Ok(Transport { commands: command_tx, events: event_rx, local_addresses, thread: Some(thread) })
    }

    pub fn local_addresses(&self) -> &[SocketAddr] {
        &self.local_addresses
    }

    pub fn events(&self) -> &Receiver<TransportEvent> {
        &self.events
    }

    pub fn media_sender(&self) -> MediaSender {
        MediaSender { commands: self.commands.clone() }
    }

    /// Creates the client's first offer, which carries every data channel and no media.
    pub fn create_channel_offer(&self) -> Result<String, TransportError> {
        self.request(|reply| Command::CreateChannelOffer { reply })
    }

    /// Accepts an offer and returns the answer. Hosts accept the client's
    /// first offer, and clients accept the host's renegotiation offers.
    pub fn accept_offer(&self, sdp: String) -> Result<String, TransportError> {
        self.request(|reply| Command::AcceptOffer { sdp, reply })
    }

    /// Creates a renegotiation offer with one video track per display and an optional audio track.
    pub fn add_media(&self, displays: Vec<u32>, audio: bool) -> Result<MediaOffer, TransportError> {
        self.request(|reply| Command::AddMedia { displays, audio, reply })
    }

    pub fn accept_answer(&self, sdp: String) -> Result<(), TransportError> {
        self.request(|reply| Command::AcceptAnswer { sdp, reply })
    }

    /// Adds a candidate that the peer trickled, an SDP `candidate:` attribute
    /// value, or None at the end of the peer's candidates.
    pub fn add_remote_candidate(&self, candidate: Option<String>) -> Result<(), TransportError> {
        self.commands.send(Command::AddRemoteCandidate { candidate }).map_err(|_| TransportError::Stopped)
    }

    pub fn send(&self, channel: Channel, data: Vec<u8>) -> Result<(), TransportError> {
        self.commands.send(Command::Send { channel, data }).map_err(|_| TransportError::Stopped)
    }

    /// Asks the host for a keyframe on a received video track with a PLI.
    pub fn request_keyframe(&self, mid: String) -> Result<(), TransportError> {
        self.commands.send(Command::RequestKeyframe { mid }).map_err(|_| TransportError::Stopped)
    }

    /// Tells the bandwidth estimator the rate the encoders could use, which it
    /// probes toward.
    pub fn set_desired_bitrate(&self, desired_kbps: u32) -> Result<(), TransportError> {
        self.commands.send(Command::SetDesiredBitrate { desired_kbps }).map_err(|_| TransportError::Stopped)
    }

    /// Tells the transport whether the peer has paused every video track.
    /// Only audio flows then, and the estimates its few packets yield fall
    /// far below the link's capacity. The transport keeps the estimate it had
    /// before the pause and starts from it again when video resumes.
    pub fn set_video_paused(&self, paused: bool) -> Result<(), TransportError> {
        self.commands.send(Command::SetVideoPaused { paused }).map_err(|_| TransportError::Stopped)
    }

    fn request<T>(
        &self,
        command: impl FnOnce(Sender<Result<T, TransportError>>) -> Command,
    ) -> Result<T, TransportError> {
        let (reply_tx, reply_rx) = crossbeam_channel::bounded(1);
        self.commands.send(command(reply_tx)).map_err(|_| TransportError::Stopped)?;
        reply_rx.recv().map_err(|_| TransportError::Stopped)?
    }
}

impl Drop for Transport {
    fn drop(&mut self) {
        let _ = self.commands.send(Command::Close);
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}
