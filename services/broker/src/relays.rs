// SPDX-License-Identifier: MPL-2.0

//! Relay credentials in coturn's shared-secret scheme (`use-auth-secret`).

use arc_broker_proto::Relays;
use hmac::{Hmac, Mac};
use sha1::Sha1;

use crate::config::RelayConfig;

/// Credentials stay valid for a working day, because coturn checks them again
/// on every allocation refresh.
pub const CREDENTIAL_LIFETIME: u64 = 24 * 60 * 60;

/// The relay settings for a device. The user name is the expiry time and the
/// device ID, and the password is the HMAC-SHA1 of the user name under the
/// secret that the broker shares with coturn.
pub fn relays_for(config: Option<&RelayConfig>, device_id: &str, now: u64) -> Relays {
    let Some(config) = config else {
        return Relays { urls: Vec::new(), username: String::new(), credential: String::new(), expires: 0 };
    };
    let expires = now + CREDENTIAL_LIFETIME;
    let username = format!("{expires}:{device_id}");
    let mut mac = Hmac::<Sha1>::new_from_slice(config.secret.as_bytes()).expect("HMAC takes keys of any length");
    mac.update(username.as_bytes());
    let credential = data_encoding::BASE64.encode(&mac.finalize().into_bytes());
    Relays { urls: config.urls.clone(), username, credential, expires }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn credentials_follow_the_shared_secret_scheme() {
        let config = RelayConfig { urls: vec!["turn:turn.example.com:3478".into()], secret: "secret".into() };
        let relays = relays_for(Some(&config), "device", 1000);
        assert_eq!(relays.username, "87400:device");
        assert_eq!(relays.expires, 87400);
        // printf '87400:device' | openssl dgst -sha1 -hmac secret -binary | base64
        assert_eq!(relays.credential, "MCLPU8oAcJe2nrTOK98sT5a7wqY=");
    }
}
