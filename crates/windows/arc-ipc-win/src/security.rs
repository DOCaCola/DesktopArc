// SPDX-License-Identifier: MPL-2.0

use windows::Win32::Foundation::{HANDLE, HLOCAL, LocalFree};
use windows::Win32::Security::Authorization::{
    ConvertSidToStringSidW, ConvertStringSecurityDescriptorToSecurityDescriptorW, SDDL_REVISION_1,
};
use windows::Win32::Security::{GetTokenInformation, PSECURITY_DESCRIPTOR, SECURITY_ATTRIBUTES, TOKEN_USER, TokenUser};
use windows::core::{HSTRING, PWSTR};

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

/// The SID of a token's user as a string such as `S-1-5-21-…`.
pub fn token_user_sid(token: HANDLE) -> windows::core::Result<String> {
    let mut size = 0u32;
    let _ = unsafe { GetTokenInformation(token, TokenUser, None, 0, &mut size) };
    // u64 elements keep the buffer aligned for TOKEN_USER.
    let mut buffer = vec![0u64; (size as usize).div_ceil(8)];
    unsafe { GetTokenInformation(token, TokenUser, Some(buffer.as_mut_ptr().cast()), size, &mut size)? };
    let user = unsafe { &*buffer.as_ptr().cast::<TOKEN_USER>() };
    let mut text = PWSTR::null();
    unsafe { ConvertSidToStringSidW(user.User.Sid, &mut text)? };
    let sid = unsafe { text.to_string() };
    unsafe { LocalFree(Some(HLOCAL(text.0.cast()))) };
    Ok(sid?)
}
