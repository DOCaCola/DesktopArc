// SPDX-License-Identifier: MPL-2.0

//! Messages on the direct-mode TLS WebSocket, design document 05.
//!
//! The client sends its device key in its hello. Both sides sign the DTLS
//! fingerprint of every session description they send, so the peer can check
//! that the DTLS handshake runs with the device it trusts.

use arc_identity::{DeviceKey, PeerRole, VerifyingKey};
use arc_proto::v1::{ErrorCode, ErrorReport};
use data_encoding::BASE64;
use serde::{Deserialize, Serialize};

use crate::SessionError;

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum Signal {
    Hello {
        /// Public device key as an uncompressed SEC1 point in base64.
        device_key: String,
        device_name: String,
        protocol_major: u32,
    },
    Offer {
        sdp: String,
        signature: String,
    },
    Answer {
        sdp: String,
        signature: String,
    },
    /// One ICE candidate that a side found after its offer or answer, an SDP
    /// `candidate:` attribute value, or None at the end of its candidates.
    /// Brokered sessions trickle candidates, design document 19. Candidates
    /// carry no signature, because the signed DTLS fingerprints already keep
    /// a forged path from reaching the session.
    Candidate {
        candidate: Option<String>,
    },
    Bye {
        reason: ByeReason,
        /// Details for logs and for the user.
        message: String,
    },
}

/// Why a side ends the session, so the other side can tell the user what
/// to do next, design document 05.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ByeReason {
    /// The user or the app on the sending side ended the session.
    Ended,
    /// The host serves another device.
    Busy,
    /// A new connection from the same device took the session over.
    Replaced,
    /// The host is shutting down.
    Shutdown,
    /// The connection to the peer broke.
    ConnectionLost,
    /// The client's protocol major version is older than the host's.
    ClientOutdated,
    /// The host's protocol major version is older than the client's.
    HostOutdated,
    /// The client removed its own pairing.
    AccessRemoved,
    /// The session sent no input for the host's idle timeout.
    IdleTimeout,
    /// The session reached the host's time limit.
    TimeLimit,
    /// Another failure, which the message describes.
    Error,
}

impl ByeReason {
    /// The reason for ending a session with this error report.
    pub fn for_report(report: &ErrorReport) -> ByeReason {
        match (report.code(), report.update_side.as_str()) {
            (ErrorCode::VersionMismatch, "client") => ByeReason::ClientOutdated,
            (ErrorCode::VersionMismatch, _) => ByeReason::HostOutdated,
            _ => ByeReason::Error,
        }
    }
}

impl Signal {
    pub fn to_json(&self) -> String {
        serde_json::to_string(self).expect("signals always serialize")
    }

    pub fn from_json(text: &str) -> Result<Signal, SessionError> {
        serde_json::from_str(text).map_err(|error| SessionError::Signaling(error.to_string()))
    }
}

/// Returns the DTLS fingerprint of a session description, the value of its
/// `a=fingerprint:` line such as `sha-256 AB:CD:...`.
pub fn dtls_fingerprint(sdp: &str) -> Option<&str> {
    sdp.lines().find_map(|line| line.trim().strip_prefix("a=fingerprint:")).map(str::trim)
}

/// Signs the DTLS fingerprint of a session description this side sends.
pub fn sign_description(key: &dyn DeviceKey, role: PeerRole, sdp: &str) -> Result<String, SessionError> {
    let fingerprint = dtls_fingerprint(sdp).ok_or(SessionError::NoFingerprint)?;
    let signature = arc_identity::sign_dtls_fingerprint(key, role, fingerprint)?;
    Ok(BASE64.encode(&signature))
}

/// Checks the peer's signature over the DTLS fingerprint of its session description.
pub fn verify_description(peer: &VerifyingKey, role: PeerRole, sdp: &str, signature: &str) -> Result<(), SessionError> {
    let fingerprint = dtls_fingerprint(sdp).ok_or(SessionError::NoFingerprint)?;
    let signature = BASE64.decode(signature.as_bytes()).map_err(|_| SessionError::BadSignature)?;
    arc_identity::verify_dtls_fingerprint(peer, role, fingerprint, &signature).map_err(|_| SessionError::BadSignature)
}

pub fn encode_device_key(key: &VerifyingKey) -> String {
    BASE64.encode(&arc_identity::encode_public_key(key))
}

pub fn decode_device_key(text: &str) -> Result<VerifyingKey, SessionError> {
    let bytes = BASE64.decode(text.as_bytes()).map_err(|error| SessionError::Signaling(error.to_string()))?;
    Ok(arc_identity::decode_public_key(&bytes)?)
}
