// SPDX-License-Identifier: MPL-2.0

//! Device enrollment over HTTP, which follows the OAuth 2.0 device
//! authorization grant with the device key bound to the request.

use std::sync::Arc;

use arc_broker_proto::enroll::{
    AuthorizeRequest, AuthorizeResponse, DeviceDescription, EnrollRequest, Enrolled, ErrorCode, ErrorResponse,
    TokenRequest,
};
use arc_identity::VerifyingKey;
use axum::Json;
use axum::extract::State;
use axum::http::StatusCode;
use axum::response::{IntoResponse, Response};
use data_encoding::{BASE64, BASE64URL_NOPAD};

use crate::store::{CodeState, DeviceRecord};
use crate::{App, unix_now};

/// Seconds until a device code expires.
pub const CODE_LIFETIME: u32 = 10 * 60;
/// Seconds between polls that the broker asks for.
pub const POLL_INTERVAL: u32 = 5;
/// Letters of user codes, consonants that read the same in every font, as
/// RFC 8628 suggests.
const USER_CODE_LETTERS: &[u8] = b"BCDFGHJKLMNPQRSTVWXZ";

pub enum ApiError {
    Refused(ErrorCode),
    Internal(anyhow::Error),
}

impl<E: Into<anyhow::Error>> From<E> for ApiError {
    fn from(error: E) -> ApiError {
        ApiError::Internal(error.into())
    }
}

impl IntoResponse for ApiError {
    fn into_response(self) -> Response {
        match self {
            ApiError::Refused(error) => {
                (StatusCode::BAD_REQUEST, Json(ErrorResponse { error, error_description: None })).into_response()
            }
            ApiError::Internal(error) => {
                tracing::error!("an enrollment request failed: {error:#}");
                StatusCode::INTERNAL_SERVER_ERROR.into_response()
            }
        }
    }
}

/// A random user code such as `WDJB-MJHT`.
fn user_code() -> String {
    let letters: Vec<char> =
        (0..8).map(|_| USER_CODE_LETTERS[rand::random::<usize>() % USER_CODE_LETTERS.len()] as char).collect();
    format!("{}-{}", String::from_iter(&letters[..4]), String::from_iter(&letters[4..]))
}

/// Brings a user code that a person typed into the form `WDJB-MJHT`.
pub fn normalize_user_code(typed: &str) -> String {
    let letters: String = typed.chars().filter(char::is_ascii_alphabetic).map(|c| c.to_ascii_uppercase()).collect();
    match letters.len() {
        8 => format!("{}-{}", &letters[..4], &letters[4..]),
        _ => letters,
    }
}

fn decode_key(key: &str) -> Result<VerifyingKey, ApiError> {
    let point = BASE64.decode(key.as_bytes()).map_err(|_| ApiError::Refused(ErrorCode::InvalidRequest))?;
    arc_identity::decode_public_key(&point).map_err(|_| ApiError::Refused(ErrorCode::InvalidRequest))
}

/// Checks the device's key and stores it in the encoding the broker compares.
fn canonical(device: DeviceDescription) -> Result<(DeviceDescription, VerifyingKey), ApiError> {
    let key = decode_key(&device.key)?;
    let encoded = BASE64.encode(&arc_identity::encode_public_key(&key));
    Ok((DeviceDescription { key: encoded, ..device }, key))
}

fn check_signature(app: &App, key: &VerifyingKey, code: &str, signature: &str) -> Result<(), ApiError> {
    let signature = BASE64.decode(signature.as_bytes()).map_err(|_| ApiError::Refused(ErrorCode::InvalidRequest))?;
    arc_identity::verify_enrollment(key, app.config.origin(), code, &signature)
        .map_err(|_| ApiError::Refused(ErrorCode::InvalidRequest))
}

fn enrolled(app: &App, record: DeviceRecord) -> Result<Json<Enrolled>, ApiError> {
    let account = app.hub.store().account(record.account_id)?;
    tracing::info!(device = record.device_id, account = account.email, role = ?record.role, "device enrolled");
    Ok(Json(Enrolled { device_id: record.device_id, account: account.to_proto() }))
}

pub async fn authorize(
    State(app): State<Arc<App>>,
    Json(request): Json<AuthorizeRequest>,
) -> Result<Json<AuthorizeResponse>, ApiError> {
    let (device, _) = canonical(request.device)?;
    let device_code = BASE64URL_NOPAD.encode(&rand::random::<[u8; 32]>());
    let user_code = user_code();
    let expires = unix_now() + u64::from(CODE_LIFETIME);
    app.hub.store().add_device_code(&device_code, &user_code, &device, expires, POLL_INTERVAL)?;
    let origin = app.config.origin();
    Ok(Json(AuthorizeResponse {
        device_code,
        verification_uri: format!("{origin}/device"),
        verification_uri_complete: format!("{origin}/device?code={user_code}"),
        user_code,
        interval: POLL_INTERVAL,
        expires_in: CODE_LIFETIME,
    }))
}

pub async fn token(State(app): State<Arc<App>>, Json(request): Json<TokenRequest>) -> Result<Json<Enrolled>, ApiError> {
    let store = app.hub.store();
    let Some(code) = store.device_code(&request.device_code)? else {
        return Err(ApiError::Refused(ErrorCode::InvalidToken));
    };
    let key = decode_key(&code.device.key)?;
    check_signature(&app, &key, &request.device_code, &request.signature)?;
    let now = unix_now();
    if code.expires <= now {
        store.remove_device_code(&request.device_code)?;
        return Err(ApiError::Refused(ErrorCode::ExpiredToken));
    }
    // A second of slack absorbs the rounding of times to whole seconds.
    if code.last_poll.is_some_and(|last| now + 1 < last + u64::from(code.interval)) {
        store.record_poll(&request.device_code, now, code.interval + POLL_INTERVAL)?;
        return Err(ApiError::Refused(ErrorCode::SlowDown));
    }
    store.record_poll(&request.device_code, now, code.interval)?;
    match (code.state, code.account_id) {
        (CodeState::Approved, Some(account_id)) => {
            let record = store
                .enroll_approved(&request.device_code, account_id, &code.device, now)?
                .map_err(ApiError::Refused)?;
            enrolled(&app, record)
        }
        (CodeState::Declined, _) => {
            store.remove_device_code(&request.device_code)?;
            Err(ApiError::Refused(ErrorCode::AccessDenied))
        }
        _ => Err(ApiError::Refused(ErrorCode::AuthorizationPending)),
    }
}

pub async fn enroll(
    State(app): State<Arc<App>>,
    Json(request): Json<EnrollRequest>,
) -> Result<Json<Enrolled>, ApiError> {
    let (device, key) = canonical(request.device)?;
    check_signature(&app, &key, &request.token, &request.signature)?;
    let record = app.hub.store().enroll_with_token(&request.token, &device, unix_now())?.map_err(ApiError::Refused)?;
    enrolled(&app, record)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn user_codes_normalize() {
        assert_eq!(normalize_user_code("wdjb mjht"), "WDJB-MJHT");
        assert_eq!(normalize_user_code("WDJB-MJHT"), "WDJB-MJHT");
        let code = user_code();
        assert_eq!(normalize_user_code(&code), code);
    }
}
