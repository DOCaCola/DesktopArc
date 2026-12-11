// SPDX-License-Identifier: MPL-2.0

//! Broker addresses such as `https://broker.example.com` and, for a
//! self-signed certificate, `https://broker.example.com/#sha256=<hex>`.

use data_encoding::HEXLOWER_PERMISSIVE;
use url::Url;

use crate::BrokerError;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BrokerAddress {
    /// Scheme, host, and a port other than 443, without a trailing slash.
    /// Broker and enrollment signatures cover it.
    origin: String,
    host: String,
    port: u16,
    /// SHA-256 of the broker's certificate, which replaces the system's
    /// trusted roots when the address carries it.
    pin: Option<[u8; 32]>,
}

impl BrokerAddress {
    pub fn parse(text: &str) -> Result<BrokerAddress, BrokerError> {
        let invalid = || BrokerError::InvalidAddress(text.to_string());
        let url = Url::parse(text).map_err(|_| invalid())?;
        if url.scheme() != "https" {
            return Err(invalid());
        }
        let host = url.host_str().ok_or_else(invalid)?.trim_start_matches('[').trim_end_matches(']').to_string();
        let port = url.port_or_known_default().ok_or_else(invalid)?;
        let pin = match url.fragment().filter(|fragment| !fragment.is_empty()) {
            None => None,
            Some(fragment) => {
                let hex = fragment.strip_prefix("sha256=").ok_or_else(invalid)?;
                let bytes = HEXLOWER_PERMISSIVE.decode(hex.as_bytes()).map_err(|_| invalid())?;
                Some(<[u8; 32]>::try_from(bytes).map_err(|_| invalid())?)
            }
        };
        Ok(BrokerAddress { origin: url.origin().ascii_serialization(), host, port, pin })
    }

    pub fn origin(&self) -> &str {
        &self.origin
    }

    pub fn host(&self) -> &str {
        &self.host
    }

    pub fn port(&self) -> u16 {
        self.port
    }

    pub fn pin(&self) -> Option<[u8; 32]> {
        self.pin
    }

    /// The origin's host and port, for the Host header and the WebSocket URL.
    pub(crate) fn authority(&self) -> &str {
        self.origin.trim_start_matches("https://")
    }
}

#[cfg(test)]
mod tests {
    use super::BrokerAddress;

    #[test]
    fn parses_addresses() {
        let address = BrokerAddress::parse("https://broker.example.com/").unwrap();
        assert_eq!(
            (address.origin(), address.host(), address.port(), address.pin()),
            ("https://broker.example.com", "broker.example.com", 443, None)
        );
        assert_eq!(address.authority(), "broker.example.com");

        let pin = "ab".repeat(32);
        let address = BrokerAddress::parse(&format!("https://[2001:db8::7]:8443/#sha256={pin}")).unwrap();
        assert_eq!(
            (address.origin(), address.host(), address.port()),
            ("https://[2001:db8::7]:8443", "2001:db8::7", 8443)
        );
        assert_eq!(address.authority(), "[2001:db8::7]:8443");
        assert_eq!(address.pin(), Some([0xab; 32]));

        assert!(BrokerAddress::parse("http://broker.example.com").is_err());
        assert!(BrokerAddress::parse("https://broker.example.com/#sha256=abcd").is_err());
        assert!(BrokerAddress::parse("https://broker.example.com/#pin").is_err());
        assert!(BrokerAddress::parse("broker.example.com").is_err());
    }
}
