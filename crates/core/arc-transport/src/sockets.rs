// SPDX-License-Identifier: MPL-2.0

use std::net::{IpAddr, SocketAddr, UdpSocket};
use std::ops::RangeInclusive;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

use crossbeam_channel::Sender;

use crate::TransportError;

/// A datagram from one of the ICE sockets.
pub(crate) struct Packet {
    pub source: SocketAddr,
    pub destination: SocketAddr,
    pub data: Vec<u8>,
}

/// One UDP socket per usable local address, each with a reader thread.
pub(crate) struct HostSockets {
    sockets: Vec<UdpSocket>,
    stop: Arc<AtomicBool>,
}

impl HostSockets {
    pub fn addresses(&self) -> Vec<SocketAddr> {
        self.sockets.iter().filter_map(|socket| socket.local_addr().ok()).collect()
    }

    pub fn send(&self, source: SocketAddr, destination: SocketAddr, data: &[u8]) {
        let Some(socket) = self.sockets.iter().find(|socket| socket.local_addr().ok() == Some(source)) else {
            tracing::warn!(%source, "no socket for transmit source");
            return;
        };
        if let Err(error) = socket.send_to(data, destination) {
            tracing::debug!(%destination, %error, "send failed");
        }
    }

    /// Starts one reader thread per socket that forwards datagrams to `packets`.
    pub fn start_readers(&self, packets: Sender<Packet>) -> Result<(), TransportError> {
        for socket in &self.sockets {
            let reader = socket.try_clone()?;
            // The timeout lets the reader see the stop flag.
            reader.set_read_timeout(Some(Duration::from_millis(200)))?;
            let destination = reader.local_addr()?;
            let packets = packets.clone();
            let stop = self.stop.clone();
            std::thread::Builder::new().name(format!("arc-udp-{destination}")).spawn(move || {
                let mut buffer = vec![0u8; 2048];
                while !stop.load(Ordering::Relaxed) {
                    match reader.recv_from(&mut buffer) {
                        Ok((len, source)) => {
                            let packet = Packet { source, destination, data: buffer[..len].to_vec() };
                            if packets.send(packet).is_err() {
                                return;
                            }
                        }
                        Err(error)
                            if matches!(
                                error.kind(),
                                std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut
                            ) => {}
                        // Windows reports ICMP port unreachable from an earlier send as a receive error.
                        Err(error) if error.kind() == std::io::ErrorKind::ConnectionReset => {}
                        Err(error) => {
                            tracing::warn!(%destination, %error, "socket receive failed");
                            return;
                        }
                    }
                }
            })?;
        }
        Ok(())
    }
}

impl Drop for HostSockets {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
    }
}

/// Binds a socket in the ICE port range on every local IPv4 address and
/// every global IPv6 address, design document 05.
pub(crate) fn bind_host_sockets(ports: &RangeInclusive<u16>) -> Result<HostSockets, TransportError> {
    let mut sockets = Vec::new();
    for interface in if_addrs::get_if_addrs()? {
        let ip = interface.ip();
        if !usable(ip) {
            continue;
        }
        match ports.clone().find_map(|port| UdpSocket::bind(SocketAddr::new(ip, port)).ok()) {
            Some(socket) => sockets.push(socket),
            None => tracing::warn!(%ip, "no free port in the ICE range"),
        }
    }
    if sockets.is_empty() {
        return Err(TransportError::NoAddress);
    }
    Ok(HostSockets { sockets, stop: Arc::new(AtomicBool::new(false)) })
}

fn usable(ip: IpAddr) -> bool {
    match ip {
        IpAddr::V4(v4) => !v4.is_loopback() && !v4.is_unspecified() && !v4.is_link_local(),
        // Global unicast, 2000::/3.
        IpAddr::V6(v6) => v6.segments()[0] & 0xe000 == 0x2000,
    }
}
