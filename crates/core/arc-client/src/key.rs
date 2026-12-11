// SPDX-License-Identifier: MPL-2.0

//! The client's device key, design document 06. Apps keep the private key in
//! a platform key store, such as the Secure Enclave of a Mac, and hand the
//! core a [`PlatformKey`]. Tools such as arc-probe keep it in a file.

use std::fmt;
use std::fs::OpenOptions;
use std::io::{ErrorKind, Write};
use std::path::Path;
use std::sync::Arc;

use anyhow::Context;
use arc_identity::{DeviceKey, IdentityError, Signature, SoftwareKey, VerifyingKey};

#[derive(Debug, thiserror::Error, uniffi::Error)]
pub enum KeyStoreError {
    #[error("{message}")]
    Failed { message: String },
}

impl From<uniffi::UnexpectedUniFFICallbackError> for KeyStoreError {
    fn from(error: uniffi::UnexpectedUniFFICallbackError) -> KeyStoreError {
        KeyStoreError::Failed { message: error.reason }
    }
}

/// This device's ECDSA P-256 key pair, whose private half stays in a key store.
#[uniffi::export(with_foreign)]
pub trait PlatformKey: Send + Sync {
    /// The public key as an uncompressed SEC1 point of 65 bytes.
    fn public_key(&self) -> Vec<u8>;

    /// Signs `message` with ECDSA P-256 over its SHA-256 hash and returns
    /// the signature as r and s, 32 bytes each.
    fn sign(&self, message: Vec<u8>) -> Result<Vec<u8>, KeyStoreError>;
}

/// A platform key as the device key that signs a session's descriptions and
/// sign-in challenges.
pub(crate) struct StoredKey {
    store: Arc<dyn PlatformKey>,
    verifying: VerifyingKey,
}

impl StoredKey {
    pub(crate) fn new(store: Arc<dyn PlatformKey>) -> Result<StoredKey, IdentityError> {
        let verifying = arc_identity::decode_public_key(&store.public_key())?;
        Ok(StoredKey { store, verifying })
    }
}

impl fmt::Debug for StoredKey {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("StoredKey").field("fingerprint", &self.fingerprint()).finish()
    }
}

impl DeviceKey for StoredKey {
    fn verifying_key(&self) -> &VerifyingKey {
        &self.verifying
    }

    fn sign(&self, message: &[u8]) -> Result<Signature, IdentityError> {
        let signature =
            self.store.sign(message.to_vec()).map_err(|error| IdentityError::KeyStore(error.to_string()))?;
        Signature::from_slice(&signature).map_err(|_| IdentityError::BadSignature)
    }
}

/// A device key whose private scalar is in a file, for tools.
pub struct FileKey(SoftwareKey);

impl FileKey {
    /// Loads the private scalar from `path`, or creates a key there on first use.
    pub fn load_or_create(path: &Path) -> anyhow::Result<Arc<FileKey>> {
        let key = match std::fs::read(path) {
            Ok(scalar) => {
                SoftwareKey::from_scalar(&scalar).with_context(|| format!("{} holds no device key", path.display()))?
            }
            Err(error) if error.kind() == ErrorKind::NotFound => {
                let key = SoftwareKey::generate();
                if let Some(parent) = path.parent() {
                    std::fs::create_dir_all(parent)?;
                }
                let mut options = OpenOptions::new();
                options.write(true).create_new(true);
                #[cfg(unix)]
                {
                    use std::os::unix::fs::OpenOptionsExt;
                    options.mode(0o600);
                }
                let mut file = options
                    .open(path)
                    .with_context(|| format!("the device key cannot be created at {}", path.display()))?;
                file.write_all(&key.scalar())?;
                key
            }
            Err(error) => {
                return Err(error).with_context(|| format!("the device key at {} cannot be read", path.display()));
            }
        };
        Ok(Arc::new(FileKey(key)))
    }
}

impl PlatformKey for FileKey {
    fn public_key(&self) -> Vec<u8> {
        arc_identity::encode_public_key(self.0.verifying_key())
    }

    fn sign(&self, message: Vec<u8>) -> Result<Vec<u8>, KeyStoreError> {
        let signature =
            DeviceKey::sign(&self.0, &message).map_err(|error| KeyStoreError::Failed { message: error.to_string() })?;
        Ok(signature.to_bytes().to_vec())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A key from the store signs what the stored key's public half verifies.
    #[test]
    fn stored_key_signs_through_the_store() {
        let directory = std::env::temp_dir().join(format!("arc-client-key-{}", std::process::id()));
        let path = directory.join("device-key");
        let file_key = FileKey::load_or_create(&path).unwrap();
        let stored = StoredKey::new(file_key.clone()).unwrap();
        assert_eq!(stored.fingerprint(), file_key.0.fingerprint());
        let host = file_key.0.fingerprint();
        let signature = arc_identity::sign_challenge(&stored, &host, b"challenge").unwrap();
        arc_identity::verify_challenge(stored.verifying_key(), &host, b"challenge", &signature).unwrap();
        std::fs::remove_file(&path).unwrap();
        std::fs::remove_dir(&directory).unwrap();
    }
}
