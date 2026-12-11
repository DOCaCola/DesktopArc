// SPDX-License-Identifier: MPL-2.0

//! Enrollment over HTTP, which follows the OAuth 2.0 device authorization
//! grant (RFC 8628) with the device key bound to the request. Every request
//! and answer is a JSON body. Failures answer with HTTP 400 and
//! [`ErrorResponse`].

use serde::{Deserialize, Serialize};

use crate::{Account, DeviceId, DeviceRole};

pub const AUTHORIZE_PATH: &str = "/v1/device/authorize";
pub const TOKEN_PATH: &str = "/v1/device/token";
pub const ENROLL_PATH: &str = "/v1/device/enroll";

/// The device that asks to join an account.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct DeviceDescription {
    pub key: String,
    pub role: DeviceRole,
    pub name: String,
    pub platform: String,
}

/// The body of [`AUTHORIZE_PATH`].
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct AuthorizeRequest {
    #[serde(flatten)]
    pub device: DeviceDescription,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct AuthorizeResponse {
    pub device_code: String,
    /// The code the user checks on the verification page, such as `WDJB-MJHT`.
    pub user_code: String,
    pub verification_uri: String,
    /// The verification page with the user code, for the QR code.
    pub verification_uri_complete: String,
    /// Seconds between polls.
    pub interval: u32,
    /// Seconds until the device code expires.
    pub expires_in: u32,
}

/// The body of [`TOKEN_PATH`].
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct TokenRequest {
    pub device_code: String,
    /// Over the enrollment context, the broker's origin, and the device code.
    pub signature: String,
}

/// The body of [`ENROLL_PATH`], which enrolls a host with a token from the
/// account's web page.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct EnrollRequest {
    pub token: String,
    #[serde(flatten)]
    pub device: DeviceDescription,
    /// Over the enrollment context, the broker's origin, and the token.
    pub signature: String,
}

/// The answer of [`TOKEN_PATH`] after approval and of [`ENROLL_PATH`].
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct Enrolled {
    pub device_id: DeviceId,
    pub account: Account,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ErrorResponse {
    pub error: ErrorCode,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub error_description: Option<String>,
}

/// Error codes of RFC 6749 and RFC 8628, and `invalid_token` for enrollment
/// tokens.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ErrorCode {
    /// The user has not approved or declined yet.
    AuthorizationPending,
    /// The device polls faster than the interval and adds 5 seconds to it.
    SlowDown,
    /// The user declined.
    AccessDenied,
    /// The device code or the enrollment token expired.
    ExpiredToken,
    /// The device code or the enrollment token is unknown or used.
    InvalidToken,
    /// The body does not parse, or its key or signature is invalid.
    InvalidRequest,
    /// Another device record already has the key.
    KeyInUse,
}
