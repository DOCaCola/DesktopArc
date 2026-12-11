// SPDX-License-Identifier: MPL-2.0

//! TLS certificate for the direct-mode listener.
//!
//! The certificate is self-signed with the device key and carries the device
//! key as its public key. A client that pinned the host key checks the key in
//! the certificate, and a client on first use shows the fingerprint for comparison.

use std::sync::Arc;

use rustls::pki_types::CertificateDer;
use rustls::sign::{CertifiedKey, Signer, SigningKey};
use rustls::{SignatureAlgorithm, SignatureScheme};

use crate::{DeviceKey, IdentityError, encode_public_key};

/// Builds the certificate and the rustls key that signs TLS handshakes with the device key.
pub fn certified_key(key: Arc<dyn DeviceKey>, host_name: &str) -> Result<Arc<CertifiedKey>, IdentityError> {
    let remote = RemoteDeviceKey { public_key: encode_public_key(key.verifying_key()), key: key.clone() };
    let key_pair = rcgen::KeyPair::from_remote(Box::new(remote)).map_err(certificate_error)?;
    let mut params = rcgen::CertificateParams::new(vec![host_name.to_string()]).map_err(certificate_error)?;
    // rcgen picks no serial number without its crypto backend. The first 16
    // bytes of the fingerprint give every key its own serial that stays the
    // same across restarts.
    params.serial_number = Some(rcgen::SerialNumber::from_slice(&key.fingerprint().as_bytes()[..16]));
    params
        .distinguished_name
        .push(rcgen::DnType::CommonName, format!("DesktopArc host {}", key.fingerprint().short_id()));
    let certificate = params.self_signed(&key_pair).map_err(certificate_error)?;
    let der: CertificateDer<'static> = certificate.der().clone();
    Ok(Arc::new(CertifiedKey::new(vec![der], Arc::new(TlsDeviceKey { key }))))
}

fn certificate_error(error: rcgen::Error) -> IdentityError {
    IdentityError::KeyStore(format!("certificate generation failed: {error}"))
}

struct RemoteDeviceKey {
    public_key: Vec<u8>,
    key: Arc<dyn DeviceKey>,
}

impl rcgen::RemoteKeyPair for RemoteDeviceKey {
    fn public_key(&self) -> &[u8] {
        &self.public_key
    }

    fn sign(&self, message: &[u8]) -> Result<Vec<u8>, rcgen::Error> {
        let signature = self.key.sign(message).map_err(|_| rcgen::Error::RemoteKeyError)?;
        Ok(signature.to_der().as_bytes().to_vec())
    }

    fn algorithm(&self) -> &'static rcgen::SignatureAlgorithm {
        &rcgen::PKCS_ECDSA_P256_SHA256
    }
}

#[derive(Debug)]
struct TlsDeviceKey {
    key: Arc<dyn DeviceKey>,
}

impl SigningKey for TlsDeviceKey {
    fn choose_scheme(&self, offered: &[SignatureScheme]) -> Option<Box<dyn Signer>> {
        offered
            .contains(&SignatureScheme::ECDSA_NISTP256_SHA256)
            .then(|| Box::new(TlsDeviceSigner { key: self.key.clone() }) as Box<dyn Signer>)
    }

    fn algorithm(&self) -> SignatureAlgorithm {
        SignatureAlgorithm::ECDSA
    }
}

#[derive(Debug)]
struct TlsDeviceSigner {
    key: Arc<dyn DeviceKey>,
}

impl Signer for TlsDeviceSigner {
    fn sign(&self, message: &[u8]) -> Result<Vec<u8>, rustls::Error> {
        let signature = self.key.sign(message).map_err(|error| rustls::Error::General(error.to_string()))?;
        Ok(signature.to_der().as_bytes().to_vec())
    }

    fn scheme(&self) -> SignatureScheme {
        SignatureScheme::ECDSA_NISTP256_SHA256
    }
}
