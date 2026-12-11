// SPDX-License-Identifier: MPL-2.0

//! The client's device key in a file, until the Keychain and DPAPI stores
//! of design document 06 take over.

use std::fs::OpenOptions;
use std::io::{ErrorKind, Write};
use std::path::Path;

use anyhow::Context;
use arc_identity::SoftwareKey;

/// Loads the private scalar from `path`, or creates a key there on first use.
pub(crate) fn load_or_create(path: &Path) -> anyhow::Result<SoftwareKey> {
    match std::fs::read(path) {
        Ok(scalar) => {
            SoftwareKey::from_scalar(&scalar).with_context(|| format!("{} holds no device key", path.display()))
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
            Ok(key)
        }
        Err(error) => Err(error).with_context(|| format!("the device key at {} cannot be read", path.display())),
    }
}
