// SPDX-License-Identifier: MPL-2.0

//! A client's signaling connection, from the direct-mode listener or the
//! broker, design documents 05 and 19.

use std::fmt;
use std::net::{IpAddr, SocketAddr};

use arc_session::signaling::Signal;
use arc_transport::{CandidatePolicy, IceServer};
use tokio::sync::mpsc;

/// A client that sent its hello and its first offer.
pub struct IncomingConnection {
    pub origin: Origin,
    /// Public device key as base64 SEC1. The listener has not verified it,
    /// and the broker has checked that it matches the key of its `incoming`.
    pub device_key: String,
    pub device_name: String,
    pub protocol_major: u32,
    pub offer_sdp: String,
    pub offer_signature: String,
    /// Later signals from the client, such as answers to renegotiation offers.
    pub signals_in: crossbeam_channel::Receiver<Signal>,
    /// Signals to the client. A bye ends the connection after it is sent.
    pub signals_out: mpsc::UnboundedSender<Signal>,
    /// The servers and candidates the session's transport uses.
    pub ice: IceSettings,
}

/// Where a connection comes from.
#[derive(Clone, Debug)]
pub enum Origin {
    /// The direct-mode listener, with the client's address.
    Direct(SocketAddr),
    /// A session the broker forwards, from a device of the host's account.
    Broker {
        session_id: String,
        /// The account's display name, which the host shows as the asking
        /// person of an attended request.
        account_name: String,
    },
}

impl Origin {
    /// The client's address, which sign-in rate limiting counts besides the
    /// client's key. Brokered sessions have none, because their signaling
    /// comes from the broker.
    pub fn address(&self) -> Option<IpAddr> {
        match self {
            Origin::Direct(peer) => Some(peer.ip()),
            Origin::Broker { .. } => None,
        }
    }

    pub fn account_name(&self) -> Option<&str> {
        match self {
            Origin::Direct(_) => None,
            Origin::Broker { account_name, .. } => Some(account_name),
        }
    }
}

impl fmt::Display for Origin {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Origin::Direct(peer) => write!(f, "{peer}"),
            Origin::Broker { session_id, .. } => write!(f, "broker session {session_id}"),
        }
    }
}

/// STUN and TURN servers and the candidates of a session. Direct-mode
/// sessions offer their host candidates only.
#[derive(Clone, Debug, Default)]
pub struct IceSettings {
    pub servers: Vec<IceServer>,
    pub policy: CandidatePolicy,
    /// HTTP proxy for TURN over TCP and TLS.
    pub proxy: Option<String>,
    /// Ask the router for a port mapping, design document 05. Brokered
    /// sessions do by default.
    pub port_mapping: bool,
}
