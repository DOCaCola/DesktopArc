// SPDX-License-Identifier: MPL-2.0

//! Session logic shared by every host, design documents 05 and 06.
//!
//! The crate holds no I/O. arc-host feeds it signaling and control messages
//! and carries out the actions it returns.

pub mod bandwidth;
pub mod catalog;
pub mod codec;
mod host;
pub mod paired;
pub mod resume;
pub mod signaling;
pub mod signin;
pub mod version;

pub use host::{
    ApprovalAnswer, ApprovalRequest, HostAction, HostInfo, HostSession, MAX_GAMEPADS, SessionState, SignInKind,
    SignInServices,
};

#[derive(Debug, thiserror::Error)]
pub enum SessionError {
    #[error("signaling message is invalid: {0}")]
    Signaling(String),
    #[error("the session description has no DTLS fingerprint")]
    NoFingerprint,
    #[error("the peer's signature does not match its device key")]
    BadSignature,
    #[error("device identity failed: {0}")]
    Identity(#[from] arc_identity::IdentityError),
    #[error("store I/O failed: {0}")]
    Io(#[from] std::io::Error),
    #[error("store does not parse: {0}")]
    Json(#[from] serde_json::Error),
}
