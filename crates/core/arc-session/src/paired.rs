// SPDX-License-Identifier: MPL-2.0

//! Client devices the host owner approved, design document 06.

use std::path::{Path, PathBuf};

use arc_identity::Fingerprint;
use arc_proto::v1::Role;
use serde::{Deserialize, Serialize};

use crate::SessionError;

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct PairedDevice {
    /// Hex form of the client's key fingerprint.
    pub fingerprint: String,
    pub device_name: String,
    /// Host account that signed in when the device was paired.
    pub account: String,
    /// Role as its protocol value.
    pub role: i32,
    /// Seconds since the Unix epoch.
    pub paired_at: u64,
}

#[derive(Debug, Default, Serialize, Deserialize)]
struct StoreFile {
    devices: Vec<PairedDevice>,
}

/// Paired devices in a JSON file under the host's data directory.
#[derive(Debug)]
pub struct PairedDeviceStore {
    path: PathBuf,
    devices: Vec<PairedDevice>,
}

impl PairedDeviceStore {
    pub fn load(path: &Path) -> Result<PairedDeviceStore, SessionError> {
        let devices = match std::fs::read_to_string(path) {
            Ok(text) => serde_json::from_str::<StoreFile>(&text)?.devices,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => Vec::new(),
            Err(error) => return Err(error.into()),
        };
        Ok(PairedDeviceStore { path: path.to_path_buf(), devices })
    }

    pub fn get(&self, fingerprint: &Fingerprint) -> Option<&PairedDevice> {
        let hex = fingerprint.to_hex();
        self.devices.iter().find(|device| device.fingerprint == hex)
    }

    pub fn role_of(&self, fingerprint: &Fingerprint) -> Option<Role> {
        self.get(fingerprint).and_then(|device| Role::try_from(device.role).ok())
    }

    pub fn devices(&self) -> &[PairedDevice] {
        &self.devices
    }

    /// Adds or replaces a device and saves the store.
    pub fn pair(&mut self, device: PairedDevice) -> Result<(), SessionError> {
        self.devices.retain(|existing| existing.fingerprint != device.fingerprint);
        self.devices.push(device);
        self.save()
    }

    pub fn unpair(&mut self, fingerprint: &Fingerprint) -> Result<(), SessionError> {
        let hex = fingerprint.to_hex();
        self.devices.retain(|device| device.fingerprint != hex);
        self.save()
    }

    /// Writes a temporary file and renames it over the store, so a crash
    /// never leaves a half-written store.
    fn save(&self) -> Result<(), SessionError> {
        let file = StoreFile { devices: self.devices.clone() };
        let temporary = self.path.with_extension("json.tmp");
        std::fs::write(&temporary, serde_json::to_vec_pretty(&file)?)?;
        std::fs::rename(&temporary, &self.path)?;
        Ok(())
    }
}
