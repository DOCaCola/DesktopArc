// SPDX-License-Identifier: MPL-2.0

//! Server-reflexive and relayed candidates, design documents 05 and 19.
//!
//! Gatherer threads resolve the servers and open the TCP connections of TURN
//! over TCP and TLS, through the HTTP proxy when one is set, so the transport
//! thread never waits for DNS or a connection. The transport thread sends the
//! STUN binding requests and runs the TURN clients. STUN and TURN over UDP
//! use the sockets of the host candidates, so a server-reflexive address is
//! the one that the peer's checks reach. Each TCP connection has a reader and
//! a writer thread, so a stalled connection never holds up the transport
//! thread.

use std::collections::{HashSet, VecDeque};
use std::io::{Read, Write};
use std::net::{IpAddr, Ipv4Addr, Ipv6Addr, Shutdown, SocketAddr, TcpStream, ToSocketAddrs, UdpSocket};
use std::sync::Arc;
use std::time::{Duration, Instant};

use crossbeam_channel::Sender;
use rustls::pki_types::ServerName;
use str0m::Candidate;
use stun_proto::types::TransportType;
use stun_proto::types::attribute::XorMappedAddress;
use stun_proto::types::message::{BINDING, Message, MessageWriteVec, TransactionId};
use stun_proto::types::prelude::*;
use turn_client_proto::api::{Transmit, TurnClientApi, TurnConfig, TurnEvent, TurnPollRet, TurnRecvRet};
use turn_client_proto::tcp::TurnClientTcp;
use turn_client_proto::types::TurnCredentials;
use turn_client_proto::udp::TurnClientUdp;
use turn_client_rustls::TurnClientRustls;

use crate::proxy::{self, HttpProxy};
use crate::sockets::{HostSockets, Packet};
use crate::{CandidatePolicy, Command, RelayLeg, TransportConfig, TransportError};

turn_client_proto::impl_client!(TurnClient, (Udp, TurnClientUdp), (Tcp, TurnClientTcp), (Tls, TurnClientRustls));

/// When a STUN binding request goes out again after the first, and when the
/// query gives up, counted from the first. RFC 8489 starts at 500 ms and
/// doubles, and three requests keep gathering within 3 seconds.
const STUN_SCHEDULE: [Duration; 3] = [Duration::from_millis(500), Duration::from_millis(1500), Duration::from_secs(3)];

/// Read size of the TCP connections to TURN servers.
const STREAM_BUFFER: usize = 16 * 1024;

/// Messages waiting for the writer of a TCP connection to a TURN server.
/// When the connection carries less than the session sends, the queue fills
/// and further datagrams are dropped, which congestion control sees as loss.
const STREAM_QUEUE: usize = 256;

/// How long one write to a TURN server's TCP connection may block before the
/// writer gives the connection up.
const STREAM_WRITE_TIMEOUT: Duration = Duration::from_secs(10);

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Scheme {
    Stun,
    TurnUdp,
    TurnTcp,
    TurnTls,
}

/// A server address after RFC 7064 and RFC 7065.
#[derive(Clone, Debug, PartialEq, Eq)]
struct ServerUrl {
    scheme: Scheme,
    host: String,
    port: u16,
}

impl ServerUrl {
    fn parse(url: &str) -> Result<ServerUrl, TransportError> {
        let invalid = || TransportError::InvalidServer(url.to_string());
        let (scheme, rest) = url.split_once(':').ok_or_else(invalid)?;
        let (address, query) = rest.split_once('?').unwrap_or((rest, ""));
        let transport = query.strip_prefix("transport=");
        let scheme = match (scheme, query, transport) {
            ("stun", "", _) => Scheme::Stun,
            ("turn", "", _) | ("turn", _, Some("udp")) => Scheme::TurnUdp,
            ("turn", _, Some("tcp")) => Scheme::TurnTcp,
            ("turns", "", _) | ("turns", _, Some("tcp")) => Scheme::TurnTls,
            _ => return Err(invalid()),
        };
        let (host, port) = match address.strip_prefix('[') {
            Some(bracketed) => {
                let (host, after) = bracketed.split_once(']').ok_or_else(invalid)?;
                let port = match after {
                    "" => None,
                    _ => Some(after.strip_prefix(':').ok_or_else(invalid)?),
                };
                (host, port)
            }
            None => match address.split_once(':') {
                Some((host, port)) => (host, Some(port)),
                None => (address, None),
            },
        };
        let default_port = if scheme == Scheme::TurnTls { 5349 } else { 3478 };
        let port = port.map(|port| port.parse::<u16>().map_err(|_| invalid())).transpose()?.unwrap_or(default_port);
        if host.is_empty() {
            return Err(invalid());
        }
        Ok(ServerUrl { scheme, host: host.to_string(), port })
    }
}

impl std::fmt::Display for ServerUrl {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let scheme = match self.scheme {
            Scheme::Stun => "stun",
            Scheme::TurnUdp | Scheme::TurnTcp => "turn",
            Scheme::TurnTls => "turns",
        };
        write!(f, "{scheme}:{}:{}", self.host, self.port)
    }
}

/// What a gatherer thread hands to the transport thread, one per server.
pub(crate) enum Gathered {
    Stun {
        servers: Vec<SocketAddr>,
    },
    TurnUdp {
        /// The server's URL as configured.
        server: String,
        servers: Vec<SocketAddr>,
        credentials: TurnCredentials,
    },
    TurnStream {
        /// The server's URL as configured.
        server: String,
        stream: TcpStream,
        tls: Option<(ServerName<'static>, Arc<rustls::ClientConfig>)>,
        credentials: TurnCredentials,
    },
    /// A router port mapping of the ICE socket at `local`.
    Mapped {
        local: SocketAddr,
        external: SocketAddr,
    },
    Failed {
        server: String,
        error: String,
    },
}

/// Starts one gatherer thread per server that the candidate policy uses and
/// returns the number of servers.
pub(crate) fn start_gathering(config: &TransportConfig, commands: &Sender<Command>) -> Result<usize, TransportError> {
    let proxy = config.proxy.as_deref().map(HttpProxy::parse).transpose()?;
    let mut servers = Vec::new();
    for server in &config.ice_servers {
        let url = ServerUrl::parse(&server.url)?;
        let used = match url.scheme {
            Scheme::Stun => config.candidate_policy != CandidatePolicy::RelayOnly,
            Scheme::TurnUdp | Scheme::TurnTcp | Scheme::TurnTls => {
                config.candidate_policy != CandidatePolicy::DirectOnly
            }
        };
        if used {
            servers.push((url, TurnCredentials::new(&server.username, &server.credential)));
        }
    }
    let count = servers.len();
    for (url, credentials) in servers {
        let commands = commands.clone();
        let proxy = proxy.clone();
        std::thread::Builder::new().name("arc-gather".into()).spawn(move || {
            let gathered = gather(&url, credentials, proxy.as_ref())
                .unwrap_or_else(|error| Gathered::Failed { server: url.to_string(), error });
            let _ = commands.send(Command::Gathered(gathered));
        })?;
    }
    Ok(count)
}

fn gather(url: &ServerUrl, credentials: TurnCredentials, proxy: Option<&HttpProxy>) -> Result<Gathered, String> {
    let resolve = || -> Result<Vec<SocketAddr>, String> {
        let servers: Vec<SocketAddr> =
            (url.host.as_str(), url.port).to_socket_addrs().map_err(|error| error.to_string())?.collect();
        Ok(servers)
    };
    let connect = || proxy::connect(&url.host, url.port, proxy).map_err(|error| error.to_string());
    let server = url.to_string();
    Ok(match url.scheme {
        Scheme::Stun => Gathered::Stun { servers: resolve()? },
        Scheme::TurnUdp => Gathered::TurnUdp { server, servers: resolve()?, credentials },
        Scheme::TurnTcp => Gathered::TurnStream { server, stream: connect()?, tls: None, credentials },
        Scheme::TurnTls => {
            let name = ServerName::try_from(url.host.clone()).map_err(|error| error.to_string())?;
            let tls = tls_config().map_err(|error| error.to_string())?;
            Gathered::TurnStream { server, stream: connect()?, tls: Some((name, tls)), credentials }
        }
    })
}

/// TLS to TURN servers checks their certificates against the system's trusted roots.
fn tls_config() -> Result<Arc<rustls::ClientConfig>, rustls::Error> {
    let provider = Arc::new(rustls::crypto::aws_lc_rs::default_provider());
    let verifier = rustls_platform_verifier::Verifier::new(provider.clone())?;
    let config = rustls::ClientConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()?
        .dangerous()
        .with_custom_certificate_verifier(Arc::new(verifier))
        .with_no_client_auth();
    Ok(Arc::new(config))
}

/// Data from the TCP connection of a relay, or None when it closed.
pub(crate) struct StreamData {
    relay: usize,
    data: Option<Vec<u8>>,
}

/// What the transport thread hands to str0m and the session.
pub(crate) enum RelayOutput {
    Candidate(Candidate),
    /// A datagram that a peer sent through a relay to its relayed address.
    Received {
        source: SocketAddr,
        destination: SocketAddr,
        data: Vec<u8>,
    },
    /// Every server answered or gave up.
    GatheringDone,
}

/// One STUN binding request from one host socket.
struct StunQuery {
    local: SocketAddr,
    server: SocketAddr,
    transaction: TransactionId,
    request: Vec<u8>,
    started: Instant,
    /// Requests sent so far.
    sent: usize,
    /// When the query sends again or gives up, None once it ended.
    due: Option<Instant>,
}

struct Relay {
    client: TurnClient,
    /// The server's URL as configured.
    server: String,
    /// The writer queue of the TCP connection of TURN over TCP and TLS.
    stream: Option<Sender<Vec<u8>>>,
    relayed: Option<SocketAddr>,
    /// Peers with a channel bound or on the way.
    peers: HashSet<SocketAddr>,
    /// When the client next needs a poll.
    wake: Option<Instant>,
    /// The allocation succeeded or failed.
    settled: bool,
}

/// The STUN queries and TURN clients of one transport.
pub(crate) struct Relays {
    /// The zero of the TURN clients' clock.
    epoch: Instant,
    /// Servers and queries whose outcome is still open.
    unsettled: usize,
    queries: Vec<StunQuery>,
    relays: Vec<Relay>,
    streams: Sender<StreamData>,
    outputs: VecDeque<RelayOutput>,
}

impl Relays {
    pub fn new(servers: usize, streams: Sender<StreamData>) -> Relays {
        let mut relays = Relays {
            epoch: Instant::now(),
            unsettled: servers + 1,
            queries: Vec::new(),
            relays: Vec::new(),
            streams,
            outputs: VecDeque::new(),
        };
        relays.settle();
        relays
    }

    pub fn next_output(&mut self) -> Option<RelayOutput> {
        self.outputs.pop_front()
    }

    pub fn has_output(&self) -> bool {
        !self.outputs.is_empty()
    }

    /// The earliest time a query or a client needs the thread.
    pub fn deadline(&self) -> Option<Instant> {
        let queries = self.queries.iter().filter_map(|query| query.due);
        let relays = self.relays.iter().filter_map(|relay| relay.wake);
        queries.chain(relays).min()
    }

    fn settle(&mut self) {
        self.unsettled -= 1;
        if self.unsettled == 0 {
            self.outputs.push_back(RelayOutput::GatheringDone);
        }
    }

    fn clock(&self, now: Instant) -> stun_proto::Instant {
        stun_proto::Instant::from_nanos(now.saturating_duration_since(self.epoch).as_nanos() as i64)
    }

    pub fn gathered(&mut self, gathered: Gathered, sockets: &HostSockets, now: Instant) {
        match gathered {
            Gathered::Stun { servers } => {
                let locals = sockets.addresses();
                for server in first_of_each_family(&servers) {
                    for &local in locals.iter().filter(|local| local.is_ipv4() == server.is_ipv4()) {
                        let request = Message::builder_request(BINDING, MessageWriteVec::new());
                        let transaction = request.transaction_id();
                        self.unsettled += 1;
                        self.queries.push(StunQuery {
                            local,
                            server,
                            transaction,
                            request: request.finish(),
                            started: now,
                            sent: 0,
                            due: Some(now),
                        });
                    }
                }
                self.settle();
                self.poll_queries(sockets, now);
            }
            Gathered::TurnUdp { server: url, servers, credentials } => {
                let route =
                    servers.iter().find_map(|&server| route_source(server, sockets).map(|local| (local, server)));
                let Some((local, server)) = route else {
                    tracing::info!(?servers, "no host socket reaches the TURN server");
                    self.settle();
                    return;
                };
                let client = TurnClientUdp::allocate(local, server, TurnConfig::new(credentials));
                self.add_relay(TurnClient::Udp(client), url, None, sockets, now);
            }
            Gathered::TurnStream { server, stream, tls, credentials } => {
                let (local, remote) = match (stream.local_addr(), stream.peer_addr()) {
                    (Ok(local), Ok(remote)) => (local, remote),
                    (Err(error), _) | (_, Err(error)) => {
                        tracing::info!(%error, "TURN connection lost before it started");
                        self.settle();
                        return;
                    }
                };
                let config = TurnConfig::new(credentials);
                let client = match tls {
                    Some((name, tls)) => TurnClient::Tls(TurnClientRustls::allocate(local, remote, config, name, tls)),
                    None => TurnClient::Tcp(TurnClientTcp::allocate(local, remote, config)),
                };
                let queue = match self.start_reader(&stream).and_then(|()| start_writer(stream)) {
                    Ok(queue) => queue,
                    Err(error) => {
                        tracing::info!(%error, "TURN connection threads failed to start");
                        self.settle();
                        return;
                    }
                };
                self.add_relay(client, server, Some(queue), sockets, now);
            }
            Gathered::Failed { server, error } => {
                tracing::info!(%server, %error, "server unreachable for ICE candidates");
                self.settle();
            }
            Gathered::Mapped { local, external } => {
                match Candidate::server_reflexive(external, local, "udp") {
                    Ok(candidate) => self.outputs.push_back(RelayOutput::Candidate(candidate)),
                    Err(error) => tracing::debug!(%error, %external, "port-mapped address unusable"),
                }
                self.settle();
            }
        }
    }

    fn start_reader(&self, stream: &TcpStream) -> std::io::Result<()> {
        let mut reader = stream.try_clone()?;
        let relay = self.relays.len();
        let streams = self.streams.clone();
        std::thread::Builder::new().name("arc-turn-tcp".into()).spawn(move || {
            let mut buffer = vec![0u8; STREAM_BUFFER];
            loop {
                let data = match reader.read(&mut buffer) {
                    Ok(0) | Err(_) => None,
                    Ok(length) => Some(buffer[..length].to_vec()),
                };
                let closed = data.is_none();
                if streams.send(StreamData { relay, data }).is_err() || closed {
                    return;
                }
            }
        })?;
        Ok(())
    }

    fn add_relay(
        &mut self,
        client: TurnClient,
        server: String,
        stream: Option<Sender<Vec<u8>>>,
        sockets: &HostSockets,
        now: Instant,
    ) {
        self.relays.push(Relay {
            client,
            server,
            stream,
            relayed: None,
            peers: HashSet::new(),
            wake: None,
            settled: false,
        });
        self.drive(self.relays.len() - 1, sockets, now);
    }

    /// The TURN server leg of a route whose local candidate is the relayed
    /// address `relayed`.
    pub fn leg(&self, relayed: SocketAddr) -> Option<RelayLeg> {
        let relay = self.relays.iter().find(|relay| relay.relayed == Some(relayed))?;
        let protocol = match relay.client {
            TurnClient::Udp(_) => "udp",
            TurnClient::Tcp(_) => "tcp",
            TurnClient::Tls(_) => "tls",
        };
        Some(RelayLeg { server: relay.server.clone(), protocol })
    }

    /// Sends due STUN requests and ends the queries whose time ran out.
    fn poll_queries(&mut self, sockets: &HostSockets, now: Instant) {
        let mut ended = 0;
        for query in &mut self.queries {
            let Some(due) = query.due.filter(|&due| due <= now) else {
                continue;
            };
            if query.sent < STUN_SCHEDULE.len() {
                sockets.send(query.local, query.server, &query.request);
                query.due = Some(query.started + STUN_SCHEDULE[query.sent]);
                query.sent += 1;
            } else {
                tracing::debug!(local = %query.local, server = %query.server, ?due, "STUN server did not answer");
                query.due = None;
                ended += 1;
            }
        }
        for _ in 0..ended {
            self.settle();
        }
    }

    /// Advances the queries and the clients to now.
    pub fn poll(&mut self, sockets: &HostSockets, now: Instant) {
        self.poll_queries(sockets, now);
        for index in 0..self.relays.len() {
            if self.relays[index].wake.is_some_and(|wake| wake <= now) {
                self.drive(index, sockets, now);
            }
        }
    }

    /// Takes a datagram that answers a STUN query or comes from a TURN
    /// server. Returns false for datagrams that belong to str0m.
    pub fn receive(&mut self, packet: &Packet, sockets: &HostSockets, now: Instant) -> bool {
        if self.answer_query(packet) {
            return true;
        }
        let Some(index) = self.relays.iter().position(|relay| {
            relay.stream.is_none()
                && relay.client.local_addr() == packet.destination
                && relay.client.remote_addr() == packet.source
        }) else {
            return false;
        };
        let transmit = Transmit::new(packet.data.as_slice(), TransportType::Udp, packet.source, packet.destination);
        let clock = self.clock(now);
        let relay = &mut self.relays[index];
        if let TurnRecvRet::PeerData(peer) = relay.client.recv(transmit, clock) {
            if let Some(relayed) = relay.relayed {
                self.outputs.push_back(RelayOutput::Received {
                    source: peer.peer,
                    destination: relayed,
                    data: peer.data().to_vec(),
                });
            }
        }
        self.drive(index, sockets, now);
        true
    }

    fn answer_query(&mut self, packet: &Packet) -> bool {
        let Ok(message) = Message::from_bytes(&packet.data) else {
            return false;
        };
        let Some(query) = self.queries.iter_mut().find(|query| {
            query.due.is_some()
                && query.local == packet.destination
                && query.server == packet.source
                && query.transaction == message.transaction_id()
        }) else {
            return false;
        };
        query.due = None;
        match message.attribute::<XorMappedAddress>() {
            Ok(mapped) => {
                let address = mapped.addr(message.transaction_id());
                // A socket without NAT in front of it already has its host candidate.
                if address != query.local {
                    match Candidate::server_reflexive(address, query.local, "udp") {
                        Ok(candidate) => self.outputs.push_back(RelayOutput::Candidate(candidate)),
                        Err(error) => tracing::debug!(%error, %address, "server-reflexive address unusable"),
                    }
                }
            }
            Err(error) => tracing::debug!(%error, server = %query.server, "STUN answer without a mapped address"),
        }
        self.settle();
        true
    }

    /// Takes data or the end of a TURN server's TCP connection.
    pub fn receive_stream(&mut self, stream: StreamData, sockets: &HostSockets, now: Instant) {
        let clock = self.clock(now);
        let relay = &mut self.relays[stream.relay];
        let Some(data) = stream.data else {
            tracing::info!(server = %relay.client.remote_addr(), "TURN server closed the connection");
            relay.client.protocol_error();
            relay.stream = None;
            self.drive(stream.relay, sockets, now);
            return;
        };
        let transmit =
            Transmit::new(data.as_slice(), TransportType::Tcp, relay.client.remote_addr(), relay.client.local_addr());
        let mut received = Vec::new();
        if let TurnRecvRet::PeerData(peer) = relay.client.recv(transmit, clock) {
            received.push((peer.peer, peer.data().to_vec()));
        }
        while let Some(peer) = relay.client.poll_recv(clock) {
            received.push((peer.peer, peer.data().to_vec()));
        }
        if let Some(relayed) = relay.relayed {
            for (source, data) in received {
                self.outputs.push_back(RelayOutput::Received { source, destination: relayed, data });
            }
        }
        self.drive(stream.relay, sockets, now);
    }

    /// Sends a datagram that str0m addressed from a relayed candidate through
    /// its relay. Returns false for datagrams from host sockets.
    pub fn send(
        &mut self,
        source: SocketAddr,
        destination: SocketAddr,
        data: &[u8],
        sockets: &HostSockets,
        now: Instant,
    ) -> bool {
        let Some(index) = self.relays.iter().position(|relay| relay.relayed == Some(source)) else {
            return false;
        };
        let clock = self.clock(now);
        let relay = &mut self.relays[index];
        // A channel also installs the permission for the peer. Until it
        // exists the datagram is lost, and ICE sends its check again.
        if relay.peers.insert(destination) {
            if let Err(error) = relay.client.bind_channel(TransportType::Udp, destination, clock) {
                tracing::debug!(%error, %destination, "TURN channel not bound");
            }
        }
        match relay.client.send_to(TransportType::Udp, destination, data, clock) {
            Ok(Some(transmit)) => {
                let transmit = transmit.build();
                relay.write(transmit.from, transmit.to, &transmit.data, sockets);
            }
            Ok(None) => {}
            Err(error) => tracing::trace!(%error, %destination, "datagram for a peer without permission dropped"),
        }
        self.drive(index, sockets, now);
        true
    }

    /// Lets a client make progress, sends what it wants sent, and takes its events.
    fn drive(&mut self, index: usize, sockets: &HostSockets, now: Instant) {
        let clock = self.clock(now);
        let relay = &mut self.relays[index];
        let wake = match relay.client.poll(clock) {
            TurnPollRet::WaitUntil(wake) => Some(self.epoch + Duration::from_nanos(wake.as_nanos().max(0) as u64)),
            TurnPollRet::Closed => None,
            // Only TCP allocations ask for sockets and closes, and relays allocate UDP.
            TurnPollRet::AllocateTcpSocket { .. } | TurnPollRet::TcpClose { .. } => None,
        };
        relay.wake = wake;
        while let Some(transmit) = relay.client.poll_transmit(clock) {
            relay.write(transmit.from, transmit.to, transmit.data.as_ref(), sockets);
        }
        let mut settled = wake.is_none() && !relay.settled;
        while let Some(event) = relay.client.poll_event() {
            match event {
                TurnEvent::AllocationCreated(TransportType::Udp, relayed) if relay.relayed.is_none() => {
                    relay.relayed = Some(relayed);
                    match Candidate::relayed(relayed, relay.client.local_addr(), "udp") {
                        Ok(candidate) => self.outputs.push_back(RelayOutput::Candidate(candidate)),
                        Err(error) => tracing::debug!(%error, %relayed, "relayed address unusable"),
                    }
                    settled |= !relay.settled;
                }
                TurnEvent::AllocationCreateFailed(family) => {
                    tracing::info!(server = %relay.client.remote_addr(), ?family, "TURN allocation failed");
                    settled |= !relay.settled;
                }
                TurnEvent::ChannelCreateFailed(_, peer) => {
                    tracing::debug!(%peer, "TURN channel failed");
                    relay.peers.remove(&peer);
                }
                _ => {}
            }
        }
        if settled {
            relay.settled = true;
            self.settle();
        }
    }

    /// Removes the allocations on the servers when the transport ends. The
    /// writers of TCP connections send what is queued and then close them.
    pub fn close(&mut self, sockets: &HostSockets) {
        let now = Instant::now();
        let clock = self.clock(now);
        for relay in &mut self.relays {
            if relay.client.delete(clock).is_ok() {
                while let Some(transmit) = relay.client.poll_transmit(clock) {
                    relay.write(transmit.from, transmit.to, transmit.data.as_ref(), sockets);
                }
            }
            relay.stream = None;
        }
    }
}

impl Relay {
    fn write(&self, from: SocketAddr, to: SocketAddr, data: &[u8], sockets: &HostSockets) {
        match &self.stream {
            Some(queue) => {
                if queue.try_send(data.to_vec()).is_err() {
                    tracing::trace!(server = %to, "datagram for a full or closed TURN connection dropped");
                }
            }
            None => sockets.send(from, to, data),
        }
    }
}

/// Starts the thread that writes queued messages to a TURN server's TCP
/// connection. It shuts the connection down when the queue's sender is gone
/// or a write fails, and the reader then reports the end.
fn start_writer(stream: TcpStream) -> std::io::Result<Sender<Vec<u8>>> {
    stream.set_write_timeout(Some(STREAM_WRITE_TIMEOUT))?;
    let (queue, pending) = crossbeam_channel::bounded::<Vec<u8>>(STREAM_QUEUE);
    std::thread::Builder::new().name("arc-turn-write".into()).spawn(move || {
        let mut stream = stream;
        for data in pending {
            if let Err(error) = stream.write_all(&data) {
                tracing::info!(%error, "write to the TURN server failed");
                break;
            }
        }
        let _ = stream.shutdown(Shutdown::Both);
    })?;
    Ok(queue)
}

/// The host socket that the system's routes use to reach the server.
fn route_source(server: SocketAddr, sockets: &HostSockets) -> Option<SocketAddr> {
    let unspecified = match server {
        SocketAddr::V4(_) => IpAddr::V4(Ipv4Addr::UNSPECIFIED),
        SocketAddr::V6(_) => IpAddr::V6(Ipv6Addr::UNSPECIFIED),
    };
    // Connecting a UDP socket picks the route without sending anything.
    let probe = UdpSocket::bind(SocketAddr::new(unspecified, 0)).ok()?;
    probe.connect(server).ok()?;
    let ip = probe.local_addr().ok()?.ip();
    sockets.addresses().into_iter().find(|address| address.ip() == ip)
}

fn first_of_each_family(servers: &[SocketAddr]) -> Vec<SocketAddr> {
    let v4 = servers.iter().find(|server| server.is_ipv4());
    let v6 = servers.iter().find(|server| server.is_ipv6());
    v4.into_iter().chain(v6).copied().collect()
}

#[cfg(test)]
mod tests {
    use super::{Scheme, ServerUrl};

    fn parse(url: &str) -> (Scheme, String, u16) {
        let url = ServerUrl::parse(url).unwrap();
        (url.scheme, url.host, url.port)
    }

    #[test]
    fn parses_server_urls() {
        assert_eq!(parse("stun:turn.example.com"), (Scheme::Stun, "turn.example.com".into(), 3478));
        assert_eq!(parse("stun:198.51.100.7:19302"), (Scheme::Stun, "198.51.100.7".into(), 19302));
        assert_eq!(
            parse("turn:turn.example.com:3478?transport=udp"),
            (Scheme::TurnUdp, "turn.example.com".into(), 3478)
        );
        assert_eq!(parse("turn:turn.example.com?transport=tcp"), (Scheme::TurnTcp, "turn.example.com".into(), 3478));
        assert_eq!(
            parse("turns:turn.example.com:443?transport=tcp"),
            (Scheme::TurnTls, "turn.example.com".into(), 443)
        );
        assert_eq!(parse("turns:turn.example.com"), (Scheme::TurnTls, "turn.example.com".into(), 5349));
        assert_eq!(parse("turn:[2001:db8::7]:3478"), (Scheme::TurnUdp, "2001:db8::7".into(), 3478));
        for bad in [
            "turn.example.com",
            "stun:",
            "stun:host?transport=udp",
            "turns:host?transport=udp",
            "turn:[2001:db8::7",
            "turn:host:port",
            "http://host",
        ] {
            assert!(ServerUrl::parse(bad).is_err(), "{bad}");
        }
    }
}
