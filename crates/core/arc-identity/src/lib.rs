// SPDX-License-Identifier: MPL-2.0

//! Device identity, design document 06.
//!
//! Every host and client device owns an ECDSA P-256 key pair. Platform layers
//! keep the private key in the TPM, DPAPI, the Secure Enclave, or the
//! Keychain and expose it through [`DeviceKey`]. The core signs DTLS
//! fingerprints and sign-in challenges with it, derives fingerprints and the
//! short ID for local network advertising, and builds the TLS certificate of
//! the direct-mode listener.

mod fingerprint;
mod software;
pub mod tls;

use p256::ecdsa::signature::Verifier;
pub use p256::ecdsa::{Signature, VerifyingKey};

pub use fingerprint::Fingerprint;
pub use software::SoftwareKey;

#[derive(Debug, thiserror::Error)]
pub enum IdentityError {
    #[error("the key store failed: {0}")]
    KeyStore(String),
    #[error("the signature is invalid")]
    BadSignature,
    #[error("the public key is invalid")]
    BadPublicKey,
}

/// A device key pair whose private half stays in a platform key store.
pub trait DeviceKey: Send + Sync + std::fmt::Debug {
    fn verifying_key(&self) -> &VerifyingKey;

    /// Signs `message` with ECDSA P-256 over its SHA-256 hash.
    fn sign(&self, message: &[u8]) -> Result<Signature, IdentityError>;

    fn fingerprint(&self) -> Fingerprint {
        Fingerprint::of(self.verifying_key())
    }
}

/// Which side of a session signed a DTLS fingerprint. Binding the role into
/// the signature keeps a host's signature from being replayed as a client's.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PeerRole {
    Host,
    Client,
}

const DTLS_CONTEXT: &[u8] = b"DesktopArc DTLS fingerprint v1\0";
const CHALLENGE_CONTEXT: &[u8] = b"DesktopArc sign-in challenge v1\0";

fn dtls_message(role: PeerRole, dtls_fingerprint: &str) -> Vec<u8> {
    let mut message = DTLS_CONTEXT.to_vec();
    message.push(match role {
        PeerRole::Host => b'H',
        PeerRole::Client => b'C',
    });
    message.extend_from_slice(dtls_fingerprint.trim().as_bytes());
    message
}

/// Signs the DTLS certificate fingerprint of this side's session description.
pub fn sign_dtls_fingerprint(
    key: &dyn DeviceKey,
    role: PeerRole,
    dtls_fingerprint: &str,
) -> Result<Vec<u8>, IdentityError> {
    Ok(key.sign(&dtls_message(role, dtls_fingerprint))?.to_der().as_bytes().to_vec())
}

/// Verifies the peer's signature over the DTLS fingerprint in its session description.
pub fn verify_dtls_fingerprint(
    peer_key: &VerifyingKey,
    role: PeerRole,
    dtls_fingerprint: &str,
    signature_der: &[u8],
) -> Result<(), IdentityError> {
    let signature = Signature::from_der(signature_der).map_err(|_| IdentityError::BadSignature)?;
    peer_key.verify(&dtls_message(role, dtls_fingerprint), &signature).map_err(|_| IdentityError::BadSignature)
}

fn challenge_message(host: &Fingerprint, challenge: &[u8]) -> Vec<u8> {
    let mut message = CHALLENGE_CONTEXT.to_vec();
    message.extend_from_slice(host.as_bytes());
    message.extend_from_slice(challenge);
    message
}

/// Signs a host's sign-in challenge for paired-device sign-in. The host's
/// fingerprint is part of the message, so a proof for one host never works on another.
pub fn sign_challenge(key: &dyn DeviceKey, host: &Fingerprint, challenge: &[u8]) -> Result<Vec<u8>, IdentityError> {
    Ok(key.sign(&challenge_message(host, challenge))?.to_der().as_bytes().to_vec())
}

pub fn verify_challenge(
    device_key: &VerifyingKey,
    host: &Fingerprint,
    challenge: &[u8],
    signature_der: &[u8],
) -> Result<(), IdentityError> {
    let signature = Signature::from_der(signature_der).map_err(|_| IdentityError::BadSignature)?;
    device_key.verify(&challenge_message(host, challenge), &signature).map_err(|_| IdentityError::BadSignature)
}

/// Encodes a public key as an uncompressed SEC1 point, the form that travels in signaling.
pub fn encode_public_key(key: &VerifyingKey) -> Vec<u8> {
    key.to_encoded_point(false).as_bytes().to_vec()
}

pub fn decode_public_key(sec1: &[u8]) -> Result<VerifyingKey, IdentityError> {
    VerifyingKey::from_sec1_bytes(sec1).map_err(|_| IdentityError::BadPublicKey)
}
