// SPDX-License-Identifier: MPL-2.0

//! The connection of hosts and clients to the broker, design document 19.
//!
//! Devices reach the broker over TLS, directly or through an HTTP proxy,
//! and check its certificate against the system's trusted roots or against
//! the SHA-256 pin in the broker address. They enroll over HTTP with the
//! functions in [`enroll`] and keep a WebSocket that [`Link`] opens again
//! with backoff whenever it drops.

mod address;
mod connect;
pub mod enroll;
mod http;
mod link;

pub use address::BrokerAddress;
pub use link::{Link, LinkEvent, LinkSettings};

use arc_broker_proto::enroll::ErrorCode;

#[derive(Debug, thiserror::Error)]
pub enum BrokerError {
    #[error("{0} is not a broker address, which looks like https://broker.example.com")]
    InvalidAddress(String),
    #[error("network: {0}")]
    Io(#[from] std::io::Error),
    #[error("TLS: {0}")]
    Tls(#[from] rustls::Error),
    #[error("WebSocket: {0}")]
    WebSocket(#[from] tokio_tungstenite::tungstenite::Error),
    #[error("the broker answered HTTP {status}: {body}")]
    Http { status: u16, body: String },
    #[error("the broker refused with {code:?}: {description}")]
    Refused { code: ErrorCode, description: String },
    #[error("the broker's answer does not fit the protocol: {0}")]
    Protocol(String),
    #[error("signing failed: {0}")]
    Identity(#[from] arc_identity::IdentityError),
    #[error("proxy: {0}")]
    Proxy(#[from] arc_transport::TransportError),
    #[error("{0} took too long")]
    Timeout(&'static str),
}

impl From<serde_json::Error> for BrokerError {
    fn from(error: serde_json::Error) -> BrokerError {
        BrokerError::Protocol(error.to_string())
    }
}
