// SPDX-License-Identifier: MPL-2.0

//! Messages between devices and the broker, design document 19.
//!
//! Devices enroll over HTTP with the bodies in [`enroll`] and keep a TLS
//! WebSocket to [`CONNECT_PATH`] that carries [`ToBroker`] and
//! [`FromBroker`] as JSON text messages. Public keys travel as uncompressed
//! SEC1 points, signatures as DER, and nonces as bytes, all in standard
//! base64. Times are Unix seconds. arc-identity signs and checks the broker
//! challenge and the enrollment codes.

pub mod enroll;

use serde::{Deserialize, Serialize};

/// The path of the WebSocket every enrolled device keeps open.
pub const CONNECT_PATH: &str = "/v1/connect";

/// A device's ID, which the broker assigns at enrollment.
pub type DeviceId = String;

/// A session's ID, which the broker picks at `connect`.
pub type SessionId = String;

/// A direct-mode signal, which the broker forwards without reading it. Devices
/// parse it as `arc_session::signaling::Signal`. Its signatures cover the
/// DTLS fingerprint, so the broker's JSON encoding does not matter.
pub type ForwardedSignal = serde_json::Value;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum DeviceRole {
    Host,
    Client,
}

/// The candidates a side of a brokered session uses.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ConnectionMode {
    /// Host, server-reflexive, port-mapped, and relayed candidates.
    Automatic,
    /// Host, server-reflexive, and port-mapped candidates.
    DirectOnly,
    /// Relayed candidates.
    RelayOnly,
}

/// STUN and TURN servers with credentials in coturn's shared-secret scheme.
/// The list is empty when the broker has no relays.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Relays {
    /// Addresses such as `stun:turn.example.com:3478` and
    /// `turns:turn.example.com:443?transport=tcp`.
    pub urls: Vec<String>,
    pub username: String,
    pub credential: String,
    /// When the credentials stop working.
    pub expires: u64,
}

/// Messages from a device to the broker.
#[derive(Debug, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum ToBroker {
    /// The answer to [`FromBroker::Challenge`].
    Authenticate {
        key: String,
        name: String,
        platform: String,
        protocol_major: u32,
        /// Over the broker context, the broker's origin, and the nonce.
        signature: String,
    },
    /// The sessions a device that connects again still runs, sent after
    /// [`FromBroker::Welcome`].
    Resume {
        session_ids: Vec<SessionId>,
    },
    /// A client asks for a session with a host of its account.
    Connect {
        /// Chosen by the client to match the answer to the request.
        request_id: u32,
        host: DeviceId,
        mode: ConnectionMode,
    },
    Signal {
        session_id: SessionId,
        signal: ForwardedSignal,
    },
    /// A host's participants, sent whenever the list changes. `users` is
    /// empty when the host keeps the names to itself or the session ended.
    Presence {
        users: Vec<String>,
        user_count: u32,
    },
    /// The device leaves its account. The broker removes its record and
    /// closes the connection, and the device enrolls again to come back.
    Leave,
}

/// Messages from the broker to a device.
#[derive(Debug, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum FromBroker {
    Challenge {
        /// 32 random bytes.
        nonce: String,
    },
    Welcome {
        device_id: DeviceId,
        account: Account,
        relays: Relays,
    },
    /// No device record has the key, so the device enrolls again.
    UnknownDevice,
    /// Every host of the account, sent to clients after `welcome`.
    Hosts {
        hosts: Vec<HostEntry>,
    },
    HostChanged {
        host: HostEntry,
    },
    HostRemoved {
        device_id: DeviceId,
    },
    /// A client of the account asks the host for a session.
    Incoming {
        session_id: SessionId,
        client: ClientEntry,
        mode: ConnectionMode,
        relays: Relays,
    },
    /// The broker's answer to a client's `connect`.
    Session {
        request_id: u32,
        session_id: SessionId,
        host: DeviceId,
        relays: Relays,
    },
    ConnectFailed {
        request_id: u32,
        reason: ConnectFailure,
        /// Seconds until the next try, with [`ConnectFailure::RateLimited`].
        #[serde(default, skip_serializing_if = "Option::is_none")]
        retry_after: Option<u32>,
        /// The side to update, with [`ConnectFailure::Version`].
        #[serde(default, skip_serializing_if = "Option::is_none")]
        update_side: Option<DeviceRole>,
    },
    Signal {
        session_id: SessionId,
        signal: ForwardedSignal,
    },
    /// The other side's broker connection stayed away for 2 minutes.
    SessionEnded {
        session_id: SessionId,
    },
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Account {
    pub email: String,
    pub display_name: String,
}

/// A host of the account with its presence.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct HostEntry {
    pub device_id: DeviceId,
    pub name: String,
    pub platform: String,
    pub key: String,
    pub online: bool,
    /// When the host's last broker connection ended, for offline hosts.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub last_seen: Option<u64>,
    pub users: Vec<String>,
    pub user_count: u32,
}

/// The client of an incoming session.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ClientEntry {
    pub device_id: DeviceId,
    /// The key the client's `hello` has to carry.
    pub key: String,
    pub name: String,
    /// The account's display name, which hosts show as the asking person.
    pub account_name: String,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ConnectFailure {
    /// The host has no broker connection.
    Offline,
    /// No host of the client's account has the device ID.
    UnknownHost,
    /// The client device or its account opened too many sessions.
    RateLimited,
    /// The host's protocol major version differs from the client's.
    Version,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn signals_pass_through_unchanged() {
        let text = r#"{"type":"signal","session_id":"s1","signal":{"candidate":null,"type":"candidate"}}"#;
        let message: FromBroker = serde_json::from_str(text).unwrap();
        let FromBroker::Signal { session_id, signal } = &message else { panic!("not a signal") };
        assert_eq!(session_id, "s1");
        assert_eq!(signal["type"], "candidate");
        assert_eq!(serde_json::to_string(&message).unwrap(), text);
    }

    #[test]
    fn connect_failed_omits_empty_details() {
        let message = FromBroker::ConnectFailed {
            request_id: 7,
            reason: ConnectFailure::Offline,
            retry_after: None,
            update_side: None,
        };
        assert_eq!(
            serde_json::to_string(&message).unwrap(),
            r#"{"type":"connect_failed","request_id":7,"reason":"offline"}"#
        );
    }
}
