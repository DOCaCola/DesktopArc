// SPDX-License-Identifier: MPL-2.0

//! The host's device key, design document 06.
//!
//! The key lives in the TPM through the Microsoft Platform Crypto Provider
//! as a machine key. Hosts without a usable TPM keep a software key whose
//! scalar DPAPI seals in machine scope, in a file only SYSTEM can read. An
//! existing key always wins, so the host's fingerprint never changes on its own.

use std::path::Path;
use std::sync::Arc;

use anyhow::Context;
use arc_identity::{DeviceKey, IdentityError, Signature, SoftwareKey, VerifyingKey};
use arc_ipc_win::security::SYSTEM_ONLY;
use sha2::{Digest, Sha256};
use windows::Win32::Foundation::{HLOCAL, LocalFree, NTE_BAD_KEYSET};
use windows::Win32::Security::Cryptography::{
    BCRYPT_ECCPUBLIC_BLOB, BCRYPT_ECDSA_P256_ALGORITHM, CERT_KEY_SPEC, CRYPT_INTEGER_BLOB, CRYPTPROTECT_LOCAL_MACHINE,
    CRYPTPROTECT_UI_FORBIDDEN, CryptProtectData, CryptUnprotectData, MS_PLATFORM_CRYPTO_PROVIDER, NCRYPT_FLAGS,
    NCRYPT_HANDLE, NCRYPT_KEY_HANDLE, NCRYPT_MACHINE_KEY_FLAG, NCRYPT_PROV_HANDLE, NCRYPT_SILENT_FLAG,
    NCryptCreatePersistedKey, NCryptExportKey, NCryptFinalizeKey, NCryptFreeObject, NCryptOpenKey,
    NCryptOpenStorageProvider, NCryptSignHash,
};
use windows::core::HSTRING;

use crate::paths::{Paths, set_file_security};

const TPM_KEY_NAME: &str = "DesktopArc Host Key";

/// Size of the header of a `BCRYPT_ECCKEY_BLOB`, the magic value and the coordinate length.
const ECC_BLOB_HEADER: usize = 8;

pub fn load_or_create(paths: &Paths) -> anyhow::Result<Arc<dyn DeviceKey>> {
    if paths.host_key.exists() {
        let key = unseal(&paths.host_key).context("the DPAPI host key cannot be opened")?;
        tracing::info!(fingerprint = %key.fingerprint().display_groups(), "host key loaded from DPAPI");
        return Ok(Arc::new(key));
    }
    if let Some(key) = TpmKey::open().context("the TPM host key exists but cannot be opened")? {
        tracing::info!(fingerprint = %key.fingerprint().display_groups(), "host key loaded from the TPM");
        return Ok(Arc::new(key));
    }
    match TpmKey::create() {
        Ok(key) => {
            tracing::info!(fingerprint = %key.fingerprint().display_groups(), "host key created in the TPM");
            Ok(Arc::new(key))
        }
        Err(error) => {
            tracing::warn!("no TPM key ({error:#}), sealing a software key with DPAPI");
            let key = SoftwareKey::generate();
            seal(&key, &paths.host_key)?;
            tracing::info!(fingerprint = %key.fingerprint().display_groups(), "host key created with DPAPI");
            Ok(Arc::new(key))
        }
    }
}

/// An open handle to the Platform Crypto Provider.
struct Provider(NCRYPT_PROV_HANDLE);

impl Provider {
    fn open() -> windows::core::Result<Provider> {
        let mut handle = NCRYPT_PROV_HANDLE::default();
        unsafe { NCryptOpenStorageProvider(&mut handle, MS_PLATFORM_CRYPTO_PROVIDER, 0)? };
        Ok(Provider(handle))
    }
}

impl Drop for Provider {
    fn drop(&mut self) {
        unsafe {
            let _ = NCryptFreeObject(NCRYPT_HANDLE(self.0.0));
        }
    }
}

/// An ECDSA P-256 machine key in the TPM.
struct TpmKey {
    key: NCRYPT_KEY_HANDLE,
    verifying: VerifyingKey,
}

// NCrypt key handles may be used from any thread.
unsafe impl Send for TpmKey {}
unsafe impl Sync for TpmKey {}

impl TpmKey {
    /// Returns `None` when this computer has no Platform Crypto Provider or no DesktopArc key in it.
    fn open() -> anyhow::Result<Option<TpmKey>> {
        let provider = match Provider::open() {
            Ok(provider) => provider,
            Err(error) => {
                tracing::info!(%error, "Platform Crypto Provider unavailable");
                return Ok(None);
            }
        };
        let mut key = NCRYPT_KEY_HANDLE::default();
        let opened = unsafe {
            NCryptOpenKey(
                provider.0,
                &mut key,
                &HSTRING::from(TPM_KEY_NAME),
                CERT_KEY_SPEC(0),
                NCRYPT_MACHINE_KEY_FLAG | NCRYPT_SILENT_FLAG,
            )
        };
        match opened {
            Ok(()) => Ok(Some(TpmKey::from_handle(key)?)),
            Err(error) if error.code() == NTE_BAD_KEYSET => Ok(None),
            Err(error) => Err(error.into()),
        }
    }

    fn create() -> anyhow::Result<TpmKey> {
        let provider = Provider::open()?;
        let mut key = NCRYPT_KEY_HANDLE::default();
        unsafe {
            NCryptCreatePersistedKey(
                provider.0,
                &mut key,
                BCRYPT_ECDSA_P256_ALGORITHM,
                &HSTRING::from(TPM_KEY_NAME),
                CERT_KEY_SPEC(0),
                NCRYPT_MACHINE_KEY_FLAG,
            )?;
        }
        let finalized = unsafe { NCryptFinalizeKey(key, NCRYPT_SILENT_FLAG) };
        if let Err(error) = finalized {
            free_key(key);
            return Err(error.into());
        }
        TpmKey::from_handle(key)
    }

    /// Takes ownership of the handle and reads the public key. The handle is
    /// freed when the export fails.
    fn from_handle(key: NCRYPT_KEY_HANDLE) -> anyhow::Result<TpmKey> {
        match export_public(key) {
            Ok(verifying) => Ok(TpmKey { key, verifying }),
            Err(error) => {
                free_key(key);
                Err(error)
            }
        }
    }
}

/// Exports the public key as a `BCRYPT_ECCPUBLIC_BLOB`, a header followed
/// by X and Y, and converts it to an uncompressed SEC1 point.
fn export_public(key: NCRYPT_KEY_HANDLE) -> anyhow::Result<VerifyingKey> {
    let mut len = 0u32;
    unsafe { NCryptExportKey(key, None, BCRYPT_ECCPUBLIC_BLOB, None, None, &mut len, NCRYPT_FLAGS(0))? };
    let mut blob = vec![0u8; len as usize];
    unsafe { NCryptExportKey(key, None, BCRYPT_ECCPUBLIC_BLOB, None, Some(&mut blob), &mut len, NCRYPT_FLAGS(0))? };
    let coordinate = u32::from_le_bytes(blob[4..ECC_BLOB_HEADER].try_into().expect("four bytes")) as usize;
    let mut sec1 = vec![0x04];
    sec1.extend_from_slice(&blob[ECC_BLOB_HEADER..ECC_BLOB_HEADER + 2 * coordinate]);
    Ok(arc_identity::decode_public_key(&sec1)?)
}

fn free_key(key: NCRYPT_KEY_HANDLE) {
    unsafe {
        let _ = NCryptFreeObject(NCRYPT_HANDLE(key.0));
    }
}

impl Drop for TpmKey {
    fn drop(&mut self) {
        free_key(self.key);
    }
}

impl std::fmt::Debug for TpmKey {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("TpmKey").field("fingerprint", &self.fingerprint()).finish()
    }
}

impl DeviceKey for TpmKey {
    fn verifying_key(&self) -> &VerifyingKey {
        &self.verifying
    }

    /// NCrypt signs a hash, and returns the signature as R and S of 32 bytes each.
    fn sign(&self, message: &[u8]) -> Result<Signature, IdentityError> {
        let hash = Sha256::digest(message);
        let mut signature = [0u8; 64];
        let mut len = 0u32;
        unsafe { NCryptSignHash(self.key, None, &hash, Some(&mut signature), &mut len, NCRYPT_SILENT_FLAG) }
            .map_err(|error| IdentityError::KeyStore(error.to_string()))?;
        Signature::from_slice(&signature[..len as usize]).map_err(|_| IdentityError::BadSignature)
    }
}

/// Seals the key's scalar with DPAPI in machine scope and writes it to a
/// file that only SYSTEM can open. The access rules go on the temporary file
/// before the sealed bytes do.
fn seal(key: &SoftwareKey, path: &Path) -> anyhow::Result<()> {
    let scalar = key.scalar();
    let input = CRYPT_INTEGER_BLOB { cbData: scalar.len() as u32, pbData: scalar.as_ptr() as *mut u8 };
    let mut output = CRYPT_INTEGER_BLOB::default();
    unsafe {
        CryptProtectData(
            &input,
            &HSTRING::from("DesktopArc host key"),
            None,
            None,
            None,
            CRYPTPROTECT_LOCAL_MACHINE | CRYPTPROTECT_UI_FORBIDDEN,
            &mut output,
        )?;
    }
    let sealed = unsafe { std::slice::from_raw_parts(output.pbData, output.cbData as usize) }.to_vec();
    unsafe {
        LocalFree(Some(HLOCAL(output.pbData.cast())));
    }
    let temporary = path.with_extension("dpapi.tmp");
    std::fs::write(&temporary, b"")?;
    set_file_security(&temporary, SYSTEM_ONLY)?;
    std::fs::write(&temporary, &sealed)?;
    std::fs::rename(&temporary, path)?;
    Ok(())
}

fn unseal(path: &Path) -> anyhow::Result<SoftwareKey> {
    let sealed = std::fs::read(path)?;
    let input = CRYPT_INTEGER_BLOB { cbData: sealed.len() as u32, pbData: sealed.as_ptr() as *mut u8 };
    let mut output = CRYPT_INTEGER_BLOB::default();
    unsafe { CryptUnprotectData(&input, None, None, None, None, CRYPTPROTECT_UI_FORBIDDEN, &mut output)? };
    let scalar = unsafe { std::slice::from_raw_parts(output.pbData, output.cbData as usize) }.to_vec();
    unsafe {
        LocalFree(Some(HLOCAL(output.pbData.cast())));
    }
    Ok(SoftwareKey::from_scalar(&scalar)?)
}
