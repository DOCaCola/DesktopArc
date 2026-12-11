// SPDX-License-Identifier: MPL-2.0

use p256::ecdsa::signature::Signer;
use p256::ecdsa::{Signature, SigningKey, VerifyingKey};

use crate::{DeviceKey, IdentityError};

/// A device key whose private scalar lives in process memory. Key stores that
/// protect the scalar themselves, such as DPAPI, load it into this type.
pub struct SoftwareKey {
    signing: SigningKey,
    verifying: VerifyingKey,
}

impl SoftwareKey {
    pub fn generate() -> SoftwareKey {
        SoftwareKey::from_signing_key(SigningKey::random(&mut rand::rngs::OsRng))
    }

    pub fn from_scalar(bytes: &[u8]) -> Result<SoftwareKey, IdentityError> {
        let signing = SigningKey::from_slice(bytes).map_err(|error| IdentityError::KeyStore(error.to_string()))?;
        Ok(SoftwareKey::from_signing_key(signing))
    }

    /// The private scalar, for key stores that seal it.
    pub fn scalar(&self) -> [u8; 32] {
        self.signing.to_bytes().into()
    }

    fn from_signing_key(signing: SigningKey) -> SoftwareKey {
        let verifying = *signing.verifying_key();
        SoftwareKey { signing, verifying }
    }
}

impl std::fmt::Debug for SoftwareKey {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("SoftwareKey").field("fingerprint", &self.fingerprint()).finish()
    }
}

impl DeviceKey for SoftwareKey {
    fn verifying_key(&self) -> &VerifyingKey {
        &self.verifying
    }

    fn sign(&self, message: &[u8]) -> Result<Signature, IdentityError> {
        Ok(self.signing.sign(message))
    }
}
