// SPDX-License-Identifier: MPL-2.0

use windows::Win32::Foundation::{HLOCAL, LocalFree};
use windows::Win32::Security::Authorization::{ConvertStringSecurityDescriptorToSecurityDescriptorW, SDDL_REVISION_1};
use windows::Win32::Security::{PSECURITY_DESCRIPTOR, SECURITY_ATTRIBUTES};
use windows::core::HSTRING;

/// Full access for SYSTEM and nobody else, protected from inherited entries.
pub const SYSTEM_ONLY: &str = "D:P(A;;GA;;;SY)";

/// A security descriptor built from SDDL, with matching security attributes.
pub struct SecurityDescriptor {
    descriptor: PSECURITY_DESCRIPTOR,
    attributes: SECURITY_ATTRIBUTES,
}

impl SecurityDescriptor {
    pub fn from_sddl(sddl: &str) -> windows::core::Result<SecurityDescriptor> {
        let mut descriptor = PSECURITY_DESCRIPTOR::default();
        unsafe {
            ConvertStringSecurityDescriptorToSecurityDescriptorW(
                &HSTRING::from(sddl),
                SDDL_REVISION_1,
                &mut descriptor,
                None,
            )?;
        }
        let attributes = SECURITY_ATTRIBUTES {
            nLength: std::mem::size_of::<SECURITY_ATTRIBUTES>() as u32,
            lpSecurityDescriptor: descriptor.0,
            bInheritHandle: false.into(),
        };
        Ok(SecurityDescriptor { descriptor, attributes })
    }

    pub fn system_only() -> windows::core::Result<SecurityDescriptor> {
        SecurityDescriptor::from_sddl(SYSTEM_ONLY)
    }

    /// Full access for SYSTEM and the account with this SID string, such as
    /// `S-1-5-21-…`, for pipes to a process that runs with a user's token.
    pub fn system_and_account(sid: &str) -> windows::core::Result<SecurityDescriptor> {
        SecurityDescriptor::from_sddl(&format!("{SYSTEM_ONLY}(A;;GA;;;{sid})"))
    }

    pub fn attributes(&self) -> *const SECURITY_ATTRIBUTES {
        &self.attributes
    }

    pub fn descriptor(&self) -> PSECURITY_DESCRIPTOR {
        self.descriptor
    }
}

impl Drop for SecurityDescriptor {
    fn drop(&mut self) {
        unsafe {
            LocalFree(Some(HLOCAL(self.descriptor.0)));
        }
    }
}
