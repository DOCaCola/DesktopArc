// SPDX-License-Identifier: MPL-2.0

//! Wake-on-LAN magic packets, design document 15.
//!
//! A magic packet is six bytes of `0xff` followed by the adapter address
//! sixteen times. Clients send one for each saved address of a host as a
//! UDP broadcast to port 9 on every local IPv4 interface that has a
//! broadcast address. The packet reaches only the client's own network
//! segments, so waking works when the host is on one of them.

use std::net::{Ipv4Addr, SocketAddrV4, UdpSocket};

use if_addrs::IfAddr;

use crate::DiscoveryError;

/// The discard port, which adapters listening for magic packets accept.
const WAKE_PORT: u16 = 9;

/// Six bytes of `0xff` and sixteen copies of the six-byte address.
const MAGIC_PACKET_LEN: usize = 6 + 16 * 6;

/// Sends a magic packet for each address on every local IPv4 interface
/// with a broadcast address. The addresses are six colon-separated hex
/// bytes, as hosts report them. A failure on one interface is logged and
/// the others still get the packets. The call fails when an address does
/// not parse or no interface sent any packet.
pub fn wake(mac_addresses: &[String]) -> Result<(), DiscoveryError> {
    let packets =
        mac_addresses.iter().map(|text| parse_mac_address(text).map(magic_packet)).collect::<Result<Vec<_>, _>>()?;
    let mut sent_on_any = false;
    for (name, address, broadcast) in broadcast_interfaces()? {
        match send_packets(address, broadcast, &packets) {
            Ok(()) => sent_on_any = true,
            Err(error) => tracing::warn!(interface = name, %address, %error, "magic packet not sent"),
        }
    }
    if !sent_on_any {
        return Err(DiscoveryError::NoBroadcastInterface);
    }
    tracing::info!(count = packets.len(), "magic packets sent");
    Ok(())
}

/// Name, address, and broadcast address of the interfaces that reach a
/// network segment, which leaves out loopback and point-to-point links.
fn broadcast_interfaces() -> Result<Vec<(String, Ipv4Addr, Ipv4Addr)>, DiscoveryError> {
    Ok(if_addrs::get_if_addrs()?
        .into_iter()
        .filter_map(|interface| match interface.addr {
            IfAddr::V4(v4) if !v4.ip.is_loopback() => v4.broadcast.map(|broadcast| (interface.name, v4.ip, broadcast)),
            _ => None,
        })
        .collect())
}

fn send_packets(address: Ipv4Addr, broadcast: Ipv4Addr, packets: &[[u8; MAGIC_PACKET_LEN]]) -> std::io::Result<()> {
    let socket = UdpSocket::bind(SocketAddrV4::new(address, 0))?;
    socket.set_broadcast(true)?;
    for packet in packets {
        socket.send_to(packet, SocketAddrV4::new(broadcast, WAKE_PORT))?;
    }
    Ok(())
}

/// Parses six hex bytes separated by colons or dashes.
fn parse_mac_address(text: &str) -> Result<[u8; 6], DiscoveryError> {
    let invalid = || DiscoveryError::MacAddress(text.to_string());
    let bytes = text
        .split([':', '-'])
        .map(|part| {
            if part.len() == 2 && part.bytes().all(|byte| byte.is_ascii_hexdigit()) {
                u8::from_str_radix(part, 16).map_err(|_| invalid())
            } else {
                Err(invalid())
            }
        })
        .collect::<Result<Vec<u8>, _>>()?;
    bytes.try_into().map_err(|_| invalid())
}

fn magic_packet(mac_address: [u8; 6]) -> [u8; MAGIC_PACKET_LEN] {
    let mut packet = [0xff; MAGIC_PACKET_LEN];
    for copy in packet[6..].chunks_exact_mut(6) {
        copy.copy_from_slice(&mac_address);
    }
    packet
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_colon_and_dash_addresses() {
        let expected = [0x00, 0x1a, 0x2b, 0x3c, 0x4d, 0xef];
        assert_eq!(parse_mac_address("00:1a:2b:3c:4d:ef").unwrap(), expected);
        assert_eq!(parse_mac_address("00-1A-2B-3C-4D-EF").unwrap(), expected);
    }

    #[test]
    fn rejects_malformed_addresses() {
        for text in
            ["", "00:1a:2b:3c:4d", "00:1a:2b:3c:4d:ef:01", "0:1a:2b:3c:4d:ef", "00:1a:2b:3c:4d:eg", "+0:1a:2b:3c:4d:ef"]
        {
            assert!(parse_mac_address(text).is_err(), "{text}");
        }
    }

    #[test]
    fn packet_repeats_the_address_after_the_sync_bytes() {
        let address = [1, 2, 3, 4, 5, 6];
        let packet = magic_packet(address);
        assert_eq!(packet[..6], [0xff; 6]);
        assert!(packet[6..].chunks_exact(6).all(|copy| copy == address));
        assert_eq!(packet[6..].chunks_exact(6).count(), 16);
    }
}
