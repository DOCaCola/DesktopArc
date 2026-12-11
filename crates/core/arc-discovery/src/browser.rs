// SPDX-License-Identifier: MPL-2.0

//! One-shot mDNS queries for hosts on the local network, design document 15.
//!
//! Each round sends a PTR query for `_desktoparc._tcp.local` on every
//! interface, each from a socket and ephemeral port of its own. Responders
//! answer queries from ports other than 5353 by unicast to the querier
//! (RFC 6762 section 6.7), so the client needs no socket on port 5353 and no
//! firewall rule. A follow-up query asks for the SRV, TXT, and address records
//! that the first answers lacked.
//!
//! One socket per interface matters on computers with virtual machine
//! bridges. mdns-sd on Windows hosts answers none of the copies when the same
//! query from the same address and port arrives through two interfaces.

use std::collections::hash_map::Entry;
use std::collections::{HashMap, HashSet};
use std::io;
use std::net::{IpAddr, Ipv4Addr, Ipv6Addr, SocketAddr, SocketAddrV4, SocketAddrV6};
use std::sync::Arc;
use std::time::Duration;

use if_addrs::{IfAddr, Interface};
use simple_dns::rdata::RData;
use simple_dns::{CLASS, Name, Packet, PacketFlag, Question, TYPE};
use socket2::SockRef;
use tokio::net::UdpSocket;
use tokio::task::JoinSet;
use tokio::time::Instant;

use crate::{DiscoveryError, HostOs};

const MDNS_PORT: u16 = 5353;
const MDNS_IPV4: Ipv4Addr = Ipv4Addr::new(224, 0, 0, 251);
const MDNS_IPV6: Ipv6Addr = Ipv6Addr::new(0xff02, 0, 0, 0, 0, 0, 0, 0xfb);
/// Time to collect answers to the PTR query.
const ANSWER_WAIT: Duration = Duration::from_millis(1000);
/// Time to collect answers to the follow-up query.
const FOLLOW_UP_WAIT: Duration = Duration::from_millis(500);
/// Rounds in a row without an answer after which a host counts as gone.
const MISSED_ROUNDS: u32 = 3;
/// The largest mDNS packet, RFC 6762 section 17.
const PACKET_SIZE: usize = 9000;

/// A host that answered on the local network.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct NearbyHost {
    /// Instance name, the host's display name.
    pub instance: String,
    /// TXT key `id`, the short ID of the host key.
    pub key_id: Option<String>,
    /// TXT key `os`.
    pub os: Option<HostOs>,
    /// TXT key `v`, the host's protocol major version.
    pub protocol_version: Option<u32>,
    /// `.local` host name from the SRV record.
    pub host_name: String,
    /// Signaling port from the SRV record.
    pub port: u16,
    /// Addresses from the A and AAAA records, those on the client's own
    /// subnets first. IPv6 link-local addresses are left out, because a
    /// connection to them needs the interface index as well.
    pub addresses: Vec<IpAddr>,
    /// TXT key `mac`, the host's adapter addresses for Wake-on-LAN.
    pub mac_addresses: Vec<String>,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum NearbyEvent {
    Found(NearbyHost),
    /// A known host changed its name, addresses, port, or TXT keys.
    Updated(NearbyHost),
    /// The host missed three rounds in a row. Carries its last record.
    Lost(NearbyHost),
}

/// Keeps the hosts of earlier rounds and reports what changed.
#[derive(Default)]
pub struct OneShotBrowser {
    /// Hosts by their lowercase instance name.
    hosts: HashMap<String, TrackedHost>,
}

struct TrackedHost {
    host: NearbyHost,
    missed: u32,
}

impl OneShotBrowser {
    pub fn new() -> OneShotBrowser {
        OneShotBrowser::default()
    }

    /// Runs one round of queries, which takes about one and a half seconds,
    /// and returns the changes since the previous round.
    pub async fn query(&mut self) -> Result<Vec<NearbyEvent>, DiscoveryError> {
        let interfaces: Vec<Interface> =
            if_addrs::get_if_addrs()?.into_iter().filter(|interface| !interface.is_loopback()).collect();
        let sockets = QuerySockets::bind(&interfaces).await;
        let mut answers = Answers::default();

        let service = arc_proto::SERVICE_TYPE.trim_end_matches('.').to_string();
        sockets.send(&query_packet(&[(service, TYPE::PTR)])?).await;
        sockets.collect(&mut answers, ANSWER_WAIT).await;

        let missing = answers.missing_questions();
        if !missing.is_empty() {
            sockets.send(&query_packet(&missing)?).await;
            sockets.collect(&mut answers, FOLLOW_UP_WAIT).await;
        }
        Ok(self.update(answers.hosts(&interfaces)))
    }

    fn update(&mut self, found: Vec<NearbyHost>) -> Vec<NearbyEvent> {
        let mut events = Vec::new();
        let mut seen = HashSet::new();
        for host in found {
            let key = host.instance.to_lowercase();
            seen.insert(key.clone());
            match self.hosts.entry(key) {
                Entry::Vacant(entry) => {
                    events.push(NearbyEvent::Found(host.clone()));
                    entry.insert(TrackedHost { host, missed: 0 });
                }
                Entry::Occupied(mut entry) => {
                    let tracked = entry.get_mut();
                    tracked.missed = 0;
                    if tracked.host != host {
                        events.push(NearbyEvent::Updated(host.clone()));
                        tracked.host = host;
                    }
                }
            }
        }
        self.hosts.retain(|key, tracked| {
            if seen.contains(key) {
                return true;
            }
            tracked.missed += 1;
            if tracked.missed < MISSED_ROUNDS {
                return true;
            }
            events.push(NearbyEvent::Lost(tracked.host.clone()));
            false
        });
        events
    }
}

fn query_packet(questions: &[(String, TYPE)]) -> Result<Vec<u8>, DiscoveryError> {
    let mut packet = Packet::new_query(0);
    for (name, record_type) in questions {
        packet.questions.push(Question::new(Name::new(name)?, (*record_type).into(), CLASS::IN.into(), false));
    }
    Ok(packet.build_bytes_vec()?)
}

/// One socket on an ephemeral port per IPv4 address and per interface with
/// IPv6. Answers arrive there by unicast.
struct QuerySockets(Vec<QuerySocket>);

struct QuerySocket {
    interface: String,
    socket: Arc<UdpSocket>,
    group: SocketAddr,
}

impl QuerySockets {
    /// Interfaces whose socket fails to open are left out of the round.
    async fn bind(interfaces: &[Interface]) -> QuerySockets {
        let mut sockets = Vec::new();
        let mut queried_v6 = HashSet::new();
        for interface in interfaces {
            let opened = match (&interface.addr, interface.index) {
                (IfAddr::V4(address), _) => bind_v4(address.ip).await,
                (IfAddr::V6(_), Some(index)) if queried_v6.insert(index) => bind_v6(index).await,
                (IfAddr::V6(_), _) => continue,
            };
            match opened {
                Ok((socket, group)) => {
                    sockets.push(QuerySocket { interface: interface.name.clone(), socket: Arc::new(socket), group })
                }
                Err(error) => tracing::debug!(interface = %interface.name, %error, "no mDNS query socket"),
            }
        }
        QuerySockets(sockets)
    }

    async fn send(&self, packet: &[u8]) {
        for query in &self.0 {
            if let Err(error) = query.socket.send_to(packet, query.group).await {
                tracing::debug!(interface = %query.interface, %error, "mDNS query not sent");
            }
        }
    }

    async fn collect(&self, answers: &mut Answers, wait: Duration) {
        let deadline = Instant::now() + wait;
        let mut receivers = JoinSet::new();
        for query in &self.0 {
            receivers.spawn(receive_until(query.socket.clone(), deadline));
        }
        while let Some(packets) = receivers.join_next().await {
            packets.expect("the receive task does not panic").iter().for_each(|packet| answers.add(packet));
        }
    }
}

async fn bind_v4(interface: Ipv4Addr) -> io::Result<(UdpSocket, SocketAddr)> {
    let socket = UdpSocket::bind((interface, 0)).await?;
    SockRef::from(&socket).set_multicast_if_v4(&interface)?;
    Ok((socket, SocketAddrV4::new(MDNS_IPV4, MDNS_PORT).into()))
}

async fn bind_v6(index: u32) -> io::Result<(UdpSocket, SocketAddr)> {
    let socket = UdpSocket::bind((Ipv6Addr::UNSPECIFIED, 0)).await?;
    SockRef::from(&socket).set_multicast_if_v6(index)?;
    Ok((socket, SocketAddrV6::new(MDNS_IPV6, MDNS_PORT, 0, index).into()))
}

/// The packets that reach the socket before the deadline.
async fn receive_until(socket: Arc<UdpSocket>, deadline: Instant) -> Vec<Vec<u8>> {
    let mut packets = Vec::new();
    let mut buffer = vec![0; PACKET_SIZE];
    loop {
        match tokio::time::timeout_at(deadline, socket.recv(&mut buffer)).await {
            Err(_elapsed) => return packets,
            Ok(Ok(length)) => packets.push(buffer[..length].to_vec()),
            // Windows reports an ICMP error for an earlier datagram on the next receive.
            Ok(Err(error)) => tracing::debug!(%error, "mDNS answer not received"),
        }
    }
}

/// Records from the answers of one round. Names are kept in lowercase,
/// because DNS names compare without regard to case.
#[derive(Default)]
struct Answers {
    /// Instance labels by full instance name, from the PTR records.
    instances: HashMap<String, String>,
    /// Target host name and port by full instance name, from the SRV records.
    services: HashMap<String, (String, u16)>,
    /// TXT keys by full instance name.
    texts: HashMap<String, HashMap<String, Option<String>>>,
    /// Addresses by host name, from the A and AAAA records.
    addresses: HashMap<String, Vec<IpAddr>>,
}

impl Answers {
    fn add(&mut self, packet: &[u8]) {
        let packet = match Packet::parse(packet) {
            Ok(packet) => packet,
            Err(error) => {
                tracing::debug!(%error, "unreadable mDNS answer");
                return;
            }
        };
        if !packet.has_flags(PacketFlag::RESPONSE) {
            return;
        }
        let service = arc_proto::SERVICE_TYPE.trim_end_matches('.');
        // Records with a TTL of 0 are goodbyes for records that just ended.
        for record in packet.answers.iter().chain(&packet.additional_records).filter(|record| record.ttl > 0) {
            let name = record.name.to_string().to_lowercase();
            match &record.rdata {
                RData::PTR(target) if name == service => {
                    let instance = target.0.get_labels().first();
                    if let Some(label) = instance {
                        let label = String::from_utf8_lossy(label.as_ref()).into_owned();
                        self.instances.insert(target.0.to_string().to_lowercase(), label);
                    }
                }
                RData::SRV(service_record) => {
                    self.services.insert(name, (service_record.target.to_string().to_lowercase(), service_record.port));
                }
                RData::TXT(text) => {
                    self.texts.insert(name, text.attributes());
                }
                RData::A(address) => self.add_address(name, Ipv4Addr::from(address.address).into()),
                RData::AAAA(address) => self.add_address(name, Ipv6Addr::from(address.address).into()),
                _ => {}
            }
        }
    }

    fn add_address(&mut self, host_name: String, address: IpAddr) {
        let addresses = self.addresses.entry(host_name).or_default();
        if !addresses.contains(&address) {
            addresses.push(address);
        }
    }

    /// Questions for the records that the answers to the PTR query lacked.
    fn missing_questions(&self) -> Vec<(String, TYPE)> {
        let mut questions = Vec::new();
        for instance in self.instances.keys() {
            match self.services.get(instance) {
                None => questions.push((instance.clone(), TYPE::SRV)),
                Some((target, _)) if !self.addresses.contains_key(target) => {
                    questions.push((target.clone(), TYPE::A));
                    questions.push((target.clone(), TYPE::AAAA));
                }
                Some(_) => {}
            }
            if !self.texts.contains_key(instance) {
                questions.push((instance.clone(), TYPE::TXT));
            }
        }
        questions
    }

    /// Every instance with an SRV record.
    fn hosts(&self, interfaces: &[Interface]) -> Vec<NearbyHost> {
        self.instances
            .iter()
            .filter_map(|(name, instance)| {
                let (target, port) = self.services.get(name)?;
                let text = self.texts.get(name);
                let value = |key: &str| text.and_then(|keys| keys.get(key).cloned().flatten());
                let mut addresses: Vec<IpAddr> = self
                    .addresses
                    .get(target)
                    .into_iter()
                    .flatten()
                    .copied()
                    .filter(|address| !matches!(address, IpAddr::V6(v6) if v6.is_unicast_link_local()))
                    .collect();
                addresses.sort_by_key(|address| (!on_local_subnet(*address, interfaces), address.is_ipv6(), *address));
                Some(NearbyHost {
                    instance: instance.clone(),
                    key_id: value("id"),
                    os: value("os").and_then(|os| HostOs::from_txt_value(&os)),
                    protocol_version: value("v").and_then(|version| version.parse().ok()),
                    host_name: target.clone(),
                    port: *port,
                    addresses,
                    mac_addresses: value("mac")
                        .map(|list| list.split(',').filter(|mac| !mac.is_empty()).map(str::to_string).collect())
                        .unwrap_or_default(),
                })
            })
            .collect()
    }
}

/// Whether the address lies in the subnet of one of the client's interfaces.
fn on_local_subnet(address: IpAddr, interfaces: &[Interface]) -> bool {
    interfaces.iter().any(|interface| match (&interface.addr, address) {
        (IfAddr::V4(own), IpAddr::V4(other)) => {
            let mask = own.netmask.to_bits();
            own.ip.to_bits() & mask == other.to_bits() & mask
        }
        (IfAddr::V6(own), IpAddr::V6(other)) => {
            let mask = own.netmask.to_bits();
            own.ip.to_bits() & mask == other.to_bits() & mask
        }
        _ => false,
    })
}
