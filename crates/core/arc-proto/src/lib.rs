// SPDX-License-Identifier: MPL-2.0

//! DesktopArc protocol: Protocol Buffers messages generated from
//! `proto/desktoparc.proto`, the fixed 20-byte input records, data channel
//! labels, and length-prefixed framing for byte streams such as pipes.

pub mod channel;
pub mod framing;
pub mod gamepad;
pub mod input;

/// Messages generated from `proto/desktoparc.proto`.
pub mod v1 {
    include!(concat!(env!("OUT_DIR"), "/desktoparc.v1.rs"));
}

pub use prost::{DecodeError, Message};

/// Protocol version. A different major version ends the session with a message
/// that names the side to update.
pub const PROTOCOL_MAJOR: u32 = 1;
pub const PROTOCOL_MINOR: u32 = 0;

/// Default TCP port of the host's direct-mode signaling listener.
pub const DEFAULT_SIGNALING_PORT: u16 = 40400;

/// Default UDP port range of the host's ICE sockets.
pub const DEFAULT_ICE_PORTS: std::ops::RangeInclusive<u16> = 40401..=40499;

/// DNS-SD service type that hosts advertise on the local network.
pub const SERVICE_TYPE: &str = "_desktoparc._tcp.local.";
