// SPDX-License-Identifier: MPL-2.0

use std::fmt;

use p256::ecdsa::VerifyingKey;
use sha2::{Digest, Sha256};

/// SHA-256 of a device's public key as an uncompressed SEC1 point.
#[derive(Clone, Copy, PartialEq, Eq, Hash)]
pub struct Fingerprint([u8; 32]);

impl Fingerprint {
    pub fn of(key: &VerifyingKey) -> Fingerprint {
        Fingerprint(Sha256::digest(key.to_encoded_point(false).as_bytes()).into())
    }

    pub fn from_bytes(bytes: [u8; 32]) -> Fingerprint {
        Fingerprint(bytes)
    }

    pub fn as_bytes(&self) -> &[u8; 32] {
        &self.0
    }

    /// First 16 bytes in lowercase base32 without padding. Local network
    /// advertisements carry it as the TXT key `id`, design document 15.
    pub fn short_id(&self) -> String {
        data_encoding::BASE32_NOPAD.encode(&self.0[..16]).to_ascii_lowercase()
    }

    /// Hex form for storage.
    pub fn to_hex(&self) -> String {
        data_encoding::HEXLOWER.encode(&self.0)
    }

    pub fn from_hex(text: &str) -> Option<Fingerprint> {
        let bytes = data_encoding::HEXLOWER_PERMISSIVE.decode(text.as_bytes()).ok()?;
        Some(Fingerprint(bytes.try_into().ok()?))
    }

    /// Form for comparison by people: the first 20 bytes as ten groups of four
    /// hex digits, which the host and the client show side by side on first use.
    pub fn display_groups(&self) -> String {
        self.0[..20].chunks(2).map(|pair| format!("{:02X}{:02X}", pair[0], pair[1])).collect::<Vec<_>>().join(" ")
    }
}

impl fmt::Debug for Fingerprint {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "Fingerprint({})", self.to_hex())
    }
}

impl fmt::Display for Fingerprint {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.display_groups())
    }
}
