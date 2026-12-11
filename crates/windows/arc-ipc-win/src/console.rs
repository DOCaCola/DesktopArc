// SPDX-License-Identifier: MPL-2.0

//! The pipe between the arc-host service and the DesktopArc credential
//! provider, design document 06.
//!
//! The provider runs inside LogonUI while the sign-in or lock screen shows,
//! connects as a client, and names its Windows session. The service sends it
//! an account to sign in, and the provider answers with the result. Each
//! message is one line of JSON. The pipe admits SYSTEM only, the account
//! LogonUI and the service run as.

use serde::{Deserialize, Serialize};
use windows::core::GUID;

pub const PIPE_NAME: &str = r"\\.\pipe\DesktopArcConsoleSignIn";

/// The credential provider's COM class.
pub const PROVIDER_CLSID: GUID = GUID::from_u128(0xeb52d84a_28c4_4b7a_a57c_6ce3330f4f0a);

/// From the provider to the service.
#[derive(Debug, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum ProviderMessage {
    /// Sent once after connecting, with the Windows session of the LogonUI
    /// process that loaded the provider.
    Ready { session: u32 },
    /// The answer to `ServiceMessage::SignIn`.
    Result { signed_in: bool, message: String },
}

/// From the service to the provider.
#[derive(Debug, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum ServiceMessage {
    /// Sign in or unlock this account. The user name is a local account,
    /// `DOMAIN\name`, or `name@domain`.
    SignIn { user_name: String, password: String },
}
