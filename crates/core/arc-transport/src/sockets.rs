// SPDX-License-Identifier: MPL-2.0

use std::net::{IpAddr, SocketAddr, UdpSocket};
use std::ops::RangeInclusive;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

use crossbeam_channel::Sender;
use rand::Rng;

use crate::TransportError;

/// Socket buffers for the bursts of a keyframe on a fast path. The system
/// defaults, 208 KB on Linux, 768 KB on macOS, and 64 KB on Windows, hold
/// only a few milliseconds of such a burst, and the receiving socket drops
/// what does not fit before the reader thread takes it. Linux caps the
/// sizes at net.core.rmem_max and net.core.wmem_max.
const RECEIVE_BUFFER_BYTES: usize = 4 * 1024 * 1024;
const SEND_BUFFER_BYTES: usize = 1024 * 1024;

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
/// every global IPv6 address, design document 05. Interfaces of virtual
/// machines on this computer stay out.
///
/// The search for a free port starts at a random port of the range, so a
/// transport rarely takes the port of the one before it. TURN over UDP
/// allocates from these sockets, and a TURN server keeps the allocation of
/// a transport that ended without deleting it, for example in a process
/// that was stopped. It answers a new allocation from the same address and
/// port with 437 Allocation Mismatch until that allocation expires.
pub(crate) fn bind_host_sockets(ports: &RangeInclusive<u16>) -> Result<HostSockets, TransportError> {
    let start = rand::thread_rng().gen_range(ports.clone());
    let search: Vec<u16> = (start..=*ports.end()).chain(*ports.start()..start).collect();
    let mut sockets = Vec::new();
    for interface in if_addrs::get_if_addrs()? {
        let ip = interface.ip();
        if !usable(ip) {
            continue;
        }
        if virtual_machine_interface(&interface.name) {
            tracing::debug!(interface = %interface.name, "virtual machine interface left out of ICE gathering");
            continue;
        }
        match search.iter().find_map(|&port| UdpSocket::bind(SocketAddr::new(ip, port)).ok()) {
            Some(socket) => {
                let options = socket2::SockRef::from(&socket);
                options.set_recv_buffer_size(RECEIVE_BUFFER_BYTES)?;
                options.set_send_buffer_size(SEND_BUFFER_BYTES)?;
                sockets.push(socket);
            }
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

/// Interfaces through which virtual machines reach this computer. Their
/// addresses lead nowhere for a peer on another computer and only add
/// candidate pairs that fail. The Virtualization framework and vmnet number
/// their bridges from 100, and bridge0 is the Thunderbolt bridge between
/// computers, which stays.
#[cfg(target_os = "macos")]
fn virtual_machine_interface(name: &str) -> bool {
    let bridge_number = name.strip_prefix("bridge").and_then(|number| number.parse::<u32>().ok());
    bridge_number.is_some_and(|number| number >= 100)
        || ["vmenet", "vmnet", "vboxnet"].iter().any(|prefix| name.starts_with(prefix))
}

/// Interfaces through which virtual machines reach this computer. An
/// external Hyper-V switch carries the computer's own network as a vEthernet
/// adapter, so only the internal switches of Hyper-V and WSL stay out by
/// their friendly names. Host-only adapters of other hypervisors stay out by
/// their adapter descriptions, because Windows names them "Ethernet 2" and
/// the like.
#[cfg(windows)]
fn virtual_machine_interface(name: &str) -> bool {
    const HOST_ONLY_DESCRIPTIONS: [&str; 2] =
        ["VirtualBox Host-Only Ethernet Adapter", "VMware Virtual Ethernet Adapter"];
    name == "vEthernet (Default Switch)"
        || name.starts_with("vEthernet (WSL")
        || adapter_description(name)
            .is_some_and(|description| HOST_ONLY_DESCRIPTIONS.iter().any(|prefix| description.starts_with(prefix)))
}

/// The description of the adapter with this friendly name, such as
/// "Realtek PCIe 5GbE Family Controller".
#[cfg(windows)]
fn adapter_description(name: &str) -> Option<String> {
    use windows::Win32::NetworkManagement::IpHelper::{
        GAA_FLAG_SKIP_ANYCAST, GAA_FLAG_SKIP_DNS_SERVER, GAA_FLAG_SKIP_MULTICAST, GAA_FLAG_SKIP_UNICAST,
        GetAdaptersAddresses, IP_ADAPTER_ADDRESSES_LH,
    };
    use windows::Win32::Networking::WinSock::AF_UNSPEC;

    let family = AF_UNSPEC.0 as u32;
    let flags = GAA_FLAG_SKIP_UNICAST | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    let mut size = 0u32;
    // The first call reports the size the adapter records need.
    unsafe { GetAdaptersAddresses(family, flags, None, None, &mut size) };
    // u64 elements give the records their 8-byte alignment.
    let mut buffer = vec![0u64; (size as usize).div_ceil(8)];
    let result = unsafe { GetAdaptersAddresses(family, flags, None, Some(buffer.as_mut_ptr().cast()), &mut size) };
    if result != 0 {
        tracing::debug!(result, "network adapters could not be listed");
        return None;
    }
    let mut adapter = buffer.as_ptr().cast::<IP_ADAPTER_ADDRESSES_LH>();
    while !adapter.is_null() {
        // GetAdaptersAddresses filled the buffer with a linked list of records.
        let record = unsafe { &*adapter };
        if unsafe { record.FriendlyName.to_string() }.is_ok_and(|friendly_name| friendly_name == name) {
            return unsafe { record.Description.to_string() }.ok();
        }
        adapter = record.Next;
    }
    None
}

#[cfg(not(any(target_os = "macos", windows)))]
fn virtual_machine_interface(_name: &str) -> bool {
    false
}

#[cfg(all(test, target_os = "macos"))]
mod tests {
    use super::virtual_machine_interface;

    #[test]
    fn skips_virtual_machine_bridges_on_macos() {
        for name in ["bridge100", "bridge110", "vmenet0", "vmnet8", "vboxnet0"] {
            assert!(virtual_machine_interface(name), "{name}");
        }
        for name in ["en0", "bridge0", "utun3", "bridgeX"] {
            assert!(!virtual_machine_interface(name), "{name}");
        }
    }
}
