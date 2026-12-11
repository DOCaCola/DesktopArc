// SPDX-License-Identifier: MPL-2.0

//! Enrollment of a device in an account, design document 19. Clients and
//! hosts show a user code and poll until the user approves on the broker's
//! page. Hosts installed without anyone present enroll with a token from
//! the account's web page instead.

use std::sync::Arc;
use std::time::Duration;

use arc_broker_proto::DeviceRole;
use arc_broker_proto::enroll::{
    AUTHORIZE_PATH, AuthorizeRequest, AuthorizeResponse, DeviceDescription, ENROLL_PATH, EnrollRequest, Enrolled,
    ErrorCode, TOKEN_PATH, TokenRequest,
};
use arc_identity::DeviceKey;
use data_encoding::BASE64;

use crate::{BrokerAddress, BrokerError, http};

/// What RFC 8628 adds to the polling interval after `slow_down`.
const SLOW_DOWN_STEP: Duration = Duration::from_secs(5);

/// The device that enrolls.
pub struct Device {
    pub key: Arc<dyn DeviceKey>,
    pub role: DeviceRole,
    pub name: String,
    pub platform: String,
}

impl Device {
    fn description(&self) -> DeviceDescription {
        DeviceDescription {
            key: BASE64.encode(&arc_identity::encode_public_key(self.key.verifying_key())),
            role: self.role,
            name: self.name.clone(),
            platform: self.platform.clone(),
        }
    }

    fn sign(&self, address: &BrokerAddress, code: &str) -> Result<String, BrokerError> {
        Ok(BASE64.encode(&arc_identity::sign_enrollment(&*self.key, address.origin(), code)?))
    }
}

/// Asks the broker for a user code, hands it to `show_code`, and polls until
/// the user approves or declines or the code expires.
pub async fn with_device_code(
    address: &BrokerAddress,
    proxy: Option<&str>,
    device: &Device,
    show_code: impl FnOnce(&AuthorizeResponse),
) -> Result<Enrolled, BrokerError> {
    let request = AuthorizeRequest { device: device.description() };
    let authorization: AuthorizeResponse = http::post(address, proxy, AUTHORIZE_PATH, &request).await?;
    show_code(&authorization);
    let request = TokenRequest {
        signature: device.sign(address, &authorization.device_code)?,
        device_code: authorization.device_code,
    };
    let mut interval = Duration::from_secs(authorization.interval.max(1) as u64);
    loop {
        tokio::time::sleep(interval).await;
        match http::post::<_, Enrolled>(address, proxy, TOKEN_PATH, &request).await {
            Ok(enrolled) => return Ok(enrolled),
            Err(BrokerError::Refused { code: ErrorCode::AuthorizationPending, .. }) => {}
            Err(BrokerError::Refused { code: ErrorCode::SlowDown, .. }) => interval += SLOW_DOWN_STEP,
            Err(error) => return Err(error),
        }
    }
}

/// Enrolls with a token from the account's web page.
pub async fn with_token(
    address: &BrokerAddress,
    proxy: Option<&str>,
    device: &Device,
    token: &str,
) -> Result<Enrolled, BrokerError> {
    let request = EnrollRequest {
        token: token.to_string(),
        device: device.description(),
        signature: device.sign(address, token)?,
    };
    http::post(address, proxy, ENROLL_PATH, &request).await
}
