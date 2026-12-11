// SPDX-License-Identifier: MPL-2.0

//! Port mappings on the router, design document 05.
//!
//! A thread asks the default gateway for a UDP mapping of the ICE socket on
//! the gateway's network, through PCP (RFC 6887), NAT-PMP (RFC 6886), or
//! UPnP IGD, in that order, and hands the mapped address to the transport
//! thread as a server-reflexive candidate. The thread renews the mapping at
//! half its lease and deletes it when the transport stops.

use std::net::{IpAddr, Ipv4Addr, SocketAddr, SocketAddrV4, UdpSocket};
use std::time::Duration;

use crossbeam_channel::{Receiver, RecvTimeoutError, Sender};
use igd_next::{AddAnyPortError, AddPortError, PortMappingProtocol, SearchOptions};

use crate::relay::Gathered;
use crate::{Command, TransportError};

/// The port of PCP and NAT-PMP servers.
const SERVER_PORT: u16 = 5351;
/// The lease each request asks for. Routers may grant less.
const LEASE: u32 = 600;
/// How long each request waits for the router's answer. RFC 6886 starts at
/// 250 ms and doubles, and three tries keep the candidate within 2 seconds.
const ANSWER_WAITS: [Duration; 3] = [Duration::from_millis(250), Duration::from_millis(500), Duration::from_secs(1)];
/// How long the UPnP search waits for the router.
const UPNP_SEARCH_TIME: Duration = Duration::from_secs(2);
const DESCRIPTION: &str = "DesktopArc session";

const PCP_VERSION: u8 = 2;
const PCP_MAP: u8 = 1;
const NAT_PMP_VERSION: u8 = 0;
const NAT_PMP_EXTERNAL_ADDRESS: u8 = 0;
const NAT_PMP_MAP_UDP: u8 = 1;
const RESPONSE: u8 = 0x80;
const UDP: u8 = 17;

enum Protocol {
    /// Routers answer renewals and deletions only from the source port of
    /// the request that created the mapping, so the mapping keeps its socket.
    Pcp {
        socket: UdpSocket,
        nonce: [u8; 12],
    },
    NatPmp {
        socket: UdpSocket,
    },
    Upnp(igd_next::Gateway),
}

struct Mapping {
    protocol: Protocol,
    local: SocketAddrV4,
    external: SocketAddrV4,
    /// Seconds the router granted, 0 for a mapping without expiry.
    lifetime: u32,
}

/// Starts the mapping thread for the IPv4 ICE sockets. Dropping the returned
/// sender deletes the mapping.
pub(crate) fn start(addresses: &[SocketAddr], commands: &Sender<Command>) -> Result<Sender<()>, TransportError> {
    let locals: Vec<SocketAddrV4> = addresses
        .iter()
        .filter_map(|address| match address {
            SocketAddr::V4(v4) => Some(*v4),
            SocketAddr::V6(_) => None,
        })
        .collect();
    let (stop_tx, stop) = crossbeam_channel::bounded(0);
    let commands = commands.clone();
    std::thread::Builder::new().name("arc-port-mapping".into()).spawn(move || run(&locals, &commands, &stop))?;
    Ok(stop_tx)
}

fn run(locals: &[SocketAddrV4], commands: &Sender<Command>, stop: &Receiver<()>) {
    let mut mapping = match create(locals) {
        Ok(mapping) => mapping,
        Err(error) => {
            let failed = Gathered::Failed { server: "port mapping".into(), error };
            commands.send(Command::Gathered(failed)).ok();
            return;
        }
    };
    tracing::info!(
        local = %mapping.local,
        external = %mapping.external,
        protocol = mapping.protocol.name(),
        lifetime = mapping.lifetime,
        "router port mapping created",
    );
    let mapped = Gathered::Mapped { local: mapping.local.into(), external: mapping.external.into() };
    if commands.send(Command::Gathered(mapped)).is_ok() {
        loop {
            let ended = match mapping.lifetime {
                0 => stop.recv().map_err(|_| RecvTimeoutError::Disconnected),
                lifetime => stop.recv_timeout(Duration::from_secs(u64::from(lifetime / 2))),
            };
            if ended != Err(RecvTimeoutError::Timeout) {
                break;
            }
            if let Err(error) = mapping.renew() {
                tracing::warn!(%error, "renewing the router port mapping failed");
            }
        }
    }
    match mapping.delete() {
        Ok(()) => tracing::info!(external = %mapping.external, "router port mapping deleted"),
        Err(error) => tracing::warn!(%error, "deleting the router port mapping failed"),
    }
}

fn create(locals: &[SocketAddrV4]) -> Result<Mapping, String> {
    let gateway =
        netdev::get_default_gateway()?.ipv4.first().copied().ok_or("the default gateway has no IPv4 address")?;
    // The ICE socket on the address that reaches the gateway.
    let probe = UdpSocket::bind((Ipv4Addr::UNSPECIFIED, 0)).map_err(|error| error.to_string())?;
    probe.connect((gateway, SERVER_PORT)).map_err(|error| error.to_string())?;
    let source = probe.local_addr().map_err(|error| error.to_string())?.ip();
    let local = *locals
        .iter()
        .find(|local| IpAddr::V4(*local.ip()) == source)
        .ok_or_else(|| format!("no ICE socket on {source}, the address that reaches the gateway {gateway}"))?;

    let socket = server_socket(gateway, local)?;
    let nonce = rand::random();
    let pcp = match pcp_map(&socket, local, nonce, LEASE, None) {
        Ok((external, lifetime)) => {
            return Ok(Mapping { protocol: Protocol::Pcp { socket, nonce }, local, external, lifetime });
        }
        Err(error) => error,
    };
    let socket = server_socket(gateway, local)?;
    let nat_pmp = match nat_pmp_map(&socket, local, LEASE, local.port()) {
        Ok((external, lifetime)) => {
            return Ok(Mapping { protocol: Protocol::NatPmp { socket }, local, external, lifetime });
        }
        Err(error) => error,
    };
    let upnp = match upnp_map(local) {
        Ok(mapping) => return Ok(mapping),
        Err(error) => error,
    };
    Err(format!("the router at {gateway} made no mapping (PCP: {pcp}, NAT-PMP: {nat_pmp}, UPnP: {upnp})"))
}

/// A socket on the ICE socket's address that talks to the gateway's PCP and NAT-PMP port.
fn server_socket(gateway: Ipv4Addr, local: SocketAddrV4) -> Result<UdpSocket, String> {
    let socket = UdpSocket::bind((*local.ip(), 0)).map_err(|error| error.to_string())?;
    socket.connect((gateway, SERVER_PORT)).map_err(|error| error.to_string())?;
    Ok(socket)
}

/// A mapping on a router that itself sits behind another NAT reaches no peer.
fn check_public(address: Ipv4Addr) -> Result<(), String> {
    let shared = address.octets()[0] == 100 && address.octets()[1] & 0xc0 == 64;
    if address.is_private() || shared || address.is_loopback() || address.is_link_local() || address.is_unspecified() {
        return Err(format!("the router's external address {address} is not public"));
    }
    Ok(())
}

/// Sends a request to the gateway's PCP and NAT-PMP port and returns the
/// first answer to its opcode, resending while none arrives. Late answers
/// to earlier requests on the socket carry another opcode or repeat an
/// answer to the same request.
fn exchange(socket: &UdpSocket, request: &[u8]) -> Result<Vec<u8>, String> {
    let mut buffer = [0u8; 1100];
    for wait in ANSWER_WAITS {
        socket.send(request).map_err(|error| error.to_string())?;
        socket.set_read_timeout(Some(wait)).map_err(|error| error.to_string())?;
        match socket.recv(&mut buffer) {
            Ok(length) if length >= 4 && buffer[1] == request[1] | RESPONSE => return Ok(buffer[..length].to_vec()),
            Ok(_) => {}
            Err(error) if matches!(error.kind(), std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut) => {}
            Err(error) if error.kind() == std::io::ErrorKind::ConnectionRefused => {
                return Err("the router does not listen on port 5351".into());
            }
            Err(error) => return Err(error.to_string()),
        }
    }
    Err("no answer".into())
}

fn pcp_request(local: SocketAddrV4, nonce: [u8; 12], lifetime: u32, suggested: SocketAddrV4) -> Vec<u8> {
    let mut request = Vec::with_capacity(60);
    request.extend([PCP_VERSION, PCP_MAP, 0, 0]);
    request.extend(lifetime.to_be_bytes());
    request.extend(local.ip().to_ipv6_mapped().octets());
    request.extend(nonce);
    request.extend([UDP, 0, 0, 0]);
    request.extend(local.port().to_be_bytes());
    request.extend(suggested.port().to_be_bytes());
    request.extend(suggested.ip().to_ipv6_mapped().octets());
    request
}

/// Creates, renews with `suggested`, or deletes with a lifetime of 0, a PCP
/// mapping, and returns the external address with the granted lifetime.
fn pcp_map(
    socket: &UdpSocket,
    local: SocketAddrV4,
    nonce: [u8; 12],
    lifetime: u32,
    suggested: Option<SocketAddrV4>,
) -> Result<(SocketAddrV4, u32), String> {
    let suggested = suggested.unwrap_or(SocketAddrV4::new(Ipv4Addr::UNSPECIFIED, 0));
    let answer = exchange(socket, &pcp_request(local, nonce, lifetime, suggested))?;
    if answer[0] != PCP_VERSION {
        return Err(format!("the router answered with version {}", answer[0]));
    }
    if answer.len() < 60 || answer[24..36] != nonce {
        return Err("the router's answer does not match the request".into());
    }
    if answer[3] != 0 {
        return Err(format!("result code {}", answer[3]));
    }
    let granted = u32::from_be_bytes(answer[4..8].try_into().expect("four bytes"));
    let port = u16::from_be_bytes([answer[42], answer[43]]);
    let octets: [u8; 16] = answer[44..60].try_into().expect("sixteen bytes");
    let address = std::net::Ipv6Addr::from(octets).to_ipv4_mapped().ok_or("the router mapped no IPv4 address")?;
    if lifetime > 0 {
        check_public(address)?;
    }
    Ok((SocketAddrV4::new(address, port), granted))
}

fn nat_pmp_result(answer: &[u8], length: usize) -> Result<(), String> {
    if answer[0] != NAT_PMP_VERSION || answer.len() < length {
        return Err("the router's answer does not match the request".into());
    }
    match u16::from_be_bytes([answer[2], answer[3]]) {
        0 => Ok(()),
        code => Err(format!("result code {code}")),
    }
}

/// Creates, renews, or deletes with a lifetime of 0, a NAT-PMP mapping, and
/// returns the external address with the granted lifetime.
fn nat_pmp_map(
    socket: &UdpSocket,
    local: SocketAddrV4,
    lifetime: u32,
    suggested_port: u16,
) -> Result<(SocketAddrV4, u32), String> {
    let answer = exchange(socket, &[NAT_PMP_VERSION, NAT_PMP_EXTERNAL_ADDRESS])?;
    nat_pmp_result(&answer, 12)?;
    let address = Ipv4Addr::new(answer[8], answer[9], answer[10], answer[11]);
    if lifetime > 0 {
        check_public(address)?;
    }
    let mut request = vec![NAT_PMP_VERSION, NAT_PMP_MAP_UDP, 0, 0];
    request.extend(local.port().to_be_bytes());
    request.extend(suggested_port.to_be_bytes());
    request.extend(lifetime.to_be_bytes());
    let answer = exchange(socket, &request)?;
    nat_pmp_result(&answer, 16)?;
    let port = u16::from_be_bytes([answer[10], answer[11]]);
    let granted = u32::from_be_bytes(answer[12..16].try_into().expect("four bytes"));
    Ok((SocketAddrV4::new(address, port), granted))
}

fn upnp_map(local: SocketAddrV4) -> Result<Mapping, String> {
    let mut options = SearchOptions::default();
    options.bind_addr = SocketAddr::new(IpAddr::V4(*local.ip()), 0);
    options.timeout = Some(UPNP_SEARCH_TIME);
    options.single_search_timeout = Some(UPNP_SEARCH_TIME);
    let gateway = igd_next::search_gateway(options).map_err(|error| error.to_string())?;
    let address = match gateway.get_external_ip().map_err(|error| error.to_string())? {
        IpAddr::V4(v4) => v4,
        IpAddr::V6(v6) => return Err(format!("the router's external address {v6} is no IPv4 address")),
    };
    check_public(address)?;
    let (port, lifetime) = upnp_add(&gateway, local)?;
    Ok(Mapping { protocol: Protocol::Upnp(gateway), local, external: SocketAddrV4::new(address, port), lifetime })
}

/// Maps the local port to the same external port, or to one the router
/// picks when another device holds it. Routers that only keep mappings
/// without expiry get one, which the thread deletes at the end.
fn upnp_add(gateway: &igd_next::Gateway, local: SocketAddrV4) -> Result<(u16, u32), String> {
    let target = SocketAddr::V4(local);
    match gateway.add_port(PortMappingProtocol::UDP, local.port(), target, LEASE, DESCRIPTION) {
        Ok(()) => return Ok((local.port(), LEASE)),
        Err(AddPortError::OnlyPermanentLeasesSupported) => {
            return gateway
                .add_port(PortMappingProtocol::UDP, local.port(), target, 0, DESCRIPTION)
                .map(|()| (local.port(), 0))
                .map_err(|error| error.to_string());
        }
        Err(AddPortError::PortInUse) => {}
        Err(error) => return Err(error.to_string()),
    }
    match gateway.add_any_port(PortMappingProtocol::UDP, target, LEASE, DESCRIPTION) {
        Ok(port) => Ok((port, LEASE)),
        Err(AddAnyPortError::OnlyPermanentLeasesSupported) => gateway
            .add_any_port(PortMappingProtocol::UDP, target, 0, DESCRIPTION)
            .map(|port| (port, 0))
            .map_err(|error| error.to_string()),
        Err(error) => Err(error.to_string()),
    }
}

impl Protocol {
    fn name(&self) -> &'static str {
        match self {
            Protocol::Pcp { .. } => "PCP",
            Protocol::NatPmp { .. } => "NAT-PMP",
            Protocol::Upnp(_) => "UPnP",
        }
    }
}

impl Mapping {
    /// Asks for the same external address again with a fresh lease.
    fn renew(&mut self) -> Result<(), String> {
        let (external, lifetime) = match &self.protocol {
            Protocol::Pcp { socket, nonce } => pcp_map(socket, self.local, *nonce, LEASE, Some(self.external))?,
            Protocol::NatPmp { socket } => nat_pmp_map(socket, self.local, LEASE, self.external.port())?,
            Protocol::Upnp(gateway) => {
                gateway
                    .add_port(
                        PortMappingProtocol::UDP,
                        self.external.port(),
                        SocketAddr::V4(self.local),
                        LEASE,
                        DESCRIPTION,
                    )
                    .map_err(|error| error.to_string())?;
                self.lifetime = LEASE;
                return Ok(());
            }
        };
        if external != self.external {
            tracing::warn!(old = %self.external, new = %external, "the router moved the port mapping");
        }
        self.lifetime = lifetime;
        Ok(())
    }

    fn delete(&self) -> Result<(), String> {
        match &self.protocol {
            Protocol::Pcp { socket, nonce } => pcp_map(socket, self.local, *nonce, 0, None).map(drop),
            Protocol::NatPmp { socket } => nat_pmp_map(socket, self.local, 0, 0).map(drop),
            Protocol::Upnp(gateway) => {
                gateway.remove_port(PortMappingProtocol::UDP, self.external.port()).map_err(|error| error.to_string())
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pcp_requests_follow_rfc_6887() {
        let local = SocketAddrV4::new(Ipv4Addr::new(192, 0, 2, 5), 40401);
        let request = pcp_request(local, [7; 12], 600, SocketAddrV4::new(Ipv4Addr::UNSPECIFIED, 0));
        assert_eq!(request.len(), 60);
        assert_eq!(&request[..8], &[2, 1, 0, 0, 0, 0, 2, 88]);
        assert_eq!(&request[8..24], &Ipv4Addr::new(192, 0, 2, 5).to_ipv6_mapped().octets());
        assert_eq!(request[36], UDP);
        assert_eq!(&request[40..44], &[0x9d, 0xd1, 0, 0]);
    }

    #[test]
    fn only_public_addresses_count() {
        assert!(check_public(Ipv4Addr::new(203, 0, 113, 9)).is_ok());
        assert!(check_public(Ipv4Addr::new(192, 168, 1, 1)).is_err());
        assert!(check_public(Ipv4Addr::new(100, 64, 0, 1)).is_err());
        assert!(check_public(Ipv4Addr::new(100, 128, 0, 1)).is_ok());
    }

    /// Answers PCP and NAT-PMP requests on the loopback interface like a
    /// router whose public address is 203.0.113.7, and returns the source
    /// of each request.
    fn fake_router(requests: usize) -> std::thread::JoinHandle<Vec<SocketAddr>> {
        let server = UdpSocket::bind((Ipv4Addr::LOCALHOST, SERVER_PORT)).expect("port 5351 is free");
        std::thread::spawn(move || {
            let mut buffer = [0u8; 1100];
            let mut peers = Vec::new();
            for _ in 0..requests {
                let (length, peer) = server.recv_from(&mut buffer).unwrap();
                let request = &buffer[..length];
                let mut answer = Vec::new();
                match (request[0], request[1]) {
                    (PCP_VERSION, PCP_MAP) => {
                        answer.extend([PCP_VERSION, PCP_MAP | RESPONSE, 0, 0]);
                        answer.extend(300u32.to_be_bytes());
                        answer.extend([0; 16]);
                        answer.extend(&request[24..42]);
                        answer.extend(40999u16.to_be_bytes());
                        answer.extend(Ipv4Addr::new(203, 0, 113, 7).to_ipv6_mapped().octets());
                    }
                    (NAT_PMP_VERSION, NAT_PMP_EXTERNAL_ADDRESS) => {
                        answer.extend([NAT_PMP_VERSION, RESPONSE, 0, 0, 0, 0, 0, 1, 203, 0, 113, 7]);
                    }
                    (NAT_PMP_VERSION, NAT_PMP_MAP_UDP) => {
                        answer.extend([NAT_PMP_VERSION, NAT_PMP_MAP_UDP | RESPONSE, 0, 0, 0, 0, 0, 1]);
                        answer.extend(&request[4..6]);
                        answer.extend(41000u16.to_be_bytes());
                        answer.extend(&request[8..12]);
                    }
                    _ => panic!("unexpected request {request:?}"),
                }
                server.send_to(&answer, peer).unwrap();
                peers.push(peer);
            }
            peers
        })
    }

    #[test]
    fn mappings_parse_router_answers() {
        let router = fake_router(4);
        let local = SocketAddrV4::new(Ipv4Addr::LOCALHOST, 40401);
        let socket = server_socket(Ipv4Addr::LOCALHOST, local).unwrap();
        let (external, lifetime) = pcp_map(&socket, local, [3; 12], LEASE, None).unwrap();
        assert_eq!(external, SocketAddrV4::new(Ipv4Addr::new(203, 0, 113, 7), 40999));
        assert_eq!(lifetime, 300);
        let pcp = Mapping { protocol: Protocol::Pcp { socket, nonce: [3; 12] }, local, external, lifetime };
        pcp.delete().unwrap();
        let socket = server_socket(Ipv4Addr::LOCALHOST, local).unwrap();
        let (external, lifetime) = nat_pmp_map(&socket, local, LEASE, local.port()).unwrap();
        assert_eq!(external, SocketAddrV4::new(Ipv4Addr::new(203, 0, 113, 7), 41000));
        assert_eq!(lifetime, LEASE);
        let peers = router.join().unwrap();
        assert_eq!(peers[0], peers[1], "the PCP mapping is deleted from the socket that created it");
    }
}
