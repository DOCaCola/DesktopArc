// SPDX-License-Identifier: MPL-2.0

//! Files of the host under `%ProgramData%\DesktopArc`.

use std::path::PathBuf;

use anyhow::Context;
use arc_ipc_win::security::SecurityDescriptor;
use windows::Win32::Security::{DACL_SECURITY_INFORMATION, PROTECTED_DACL_SECURITY_INFORMATION, SetFileSecurityW};
use windows::core::HSTRING;

/// SYSTEM and Administrators get full access, inherited by every file the
/// host creates below the directory.
const DATA_DIRECTORY_SDDL: &str = "D:P(A;OICI;GA;;;SY)(A;OICI;GA;;;BA)";

#[derive(Clone, Debug)]
pub struct Paths {
    pub data: PathBuf,
    pub config: PathBuf,
    pub paired_devices: PathBuf,
    pub display_restore: PathBuf,
    pub audit_log: PathBuf,
    pub logs: PathBuf,
    pub host_key: PathBuf,
    pub install_state: PathBuf,
}

impl Paths {
    pub fn locate() -> anyhow::Result<Paths> {
        let program_data =
            std::env::var_os("ProgramData").context("the ProgramData environment variable is not set")?;
        let data = PathBuf::from(program_data).join("DesktopArc");
        Ok(Paths {
            config: data.join("host.toml"),
            paired_devices: data.join("paired-devices.json"),
            display_restore: data.join("display-restore.json"),
            audit_log: data.join("audit.log"),
            logs: data.join("logs"),
            host_key: data.join("host-key.dpapi"),
            install_state: data.join("install-state.json"),
            data,
        })
    }

    /// Creates the data directory with its access rules and the log directory.
    pub fn prepare(&self) -> anyhow::Result<()> {
        std::fs::create_dir_all(&self.data)?;
        set_file_security(&self.data, DATA_DIRECTORY_SDDL)
            .with_context(|| format!("access rules for {}", self.data.display()))?;
        std::fs::create_dir_all(&self.logs)?;
        Ok(())
    }
}

/// Replaces the access rules of a file or directory with the given SDDL and
/// blocks inherited entries.
pub fn set_file_security(path: &std::path::Path, sddl: &str) -> windows::core::Result<()> {
    let descriptor = SecurityDescriptor::from_sddl(sddl)?;
    let applied = unsafe {
        SetFileSecurityW(
            &HSTRING::from(path.as_os_str()),
            DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
            descriptor.descriptor(),
        )
    };
    if applied.as_bool() { Ok(()) } else { Err(windows::core::Error::from_win32()) }
}
