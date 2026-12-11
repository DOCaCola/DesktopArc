// SPDX-License-Identifier: MPL-2.0

//! Host account sign-in with `LogonUser`, design document 06.
//!
//! Members of the local Administrators group sign in as owners and every
//! other account as a controller. A UAC-filtered administrator token lists
//! Administrators as a deny-only group, which still counts.

use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};

use arc_proto::v1::Role;
use arc_session::signin::{AuthError, Authenticator, VerifiedAccount};
use windows::Win32::Foundation::{
    ERROR_ACCOUNT_DISABLED, ERROR_ACCOUNT_EXPIRED, ERROR_ACCOUNT_LOCKED_OUT, ERROR_ACCOUNT_RESTRICTION,
    ERROR_INVALID_LOGON_HOURS, ERROR_INVALID_WORKSTATION, ERROR_LOGON_FAILURE, ERROR_LOGON_TYPE_NOT_GRANTED,
    ERROR_PASSWORD_EXPIRED, ERROR_PASSWORD_MUST_CHANGE, HANDLE, WIN32_ERROR,
};
use windows::Win32::Security::{
    CreateWellKnownSid, EqualSid, GetTokenInformation, LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, LogonUserW,
    PSID, TOKEN_GROUPS, TokenGroups, WinBuiltinAdministratorsSid,
};
use windows::core::{HSTRING, PCWSTR};

/// Largest SID, `SECURITY_MAX_SID_SIZE`.
const MAX_SID_SIZE: usize = 68;

/// Errors that describe the account or the credentials. The client sees the
/// same rejection for all of them, so a caller cannot probe which accounts
/// exist or are disabled. The log keeps the detail.
const REJECTIONS: [WIN32_ERROR; 8] = [
    ERROR_LOGON_FAILURE,
    ERROR_ACCOUNT_RESTRICTION,
    ERROR_ACCOUNT_DISABLED,
    ERROR_ACCOUNT_EXPIRED,
    ERROR_ACCOUNT_LOCKED_OUT,
    ERROR_LOGON_TYPE_NOT_GRANTED,
    ERROR_INVALID_LOGON_HOURS,
    ERROR_INVALID_WORKSTATION,
];

/// Errors that Windows returns only after the password checked out, so the
/// client may learn that the password needs changing.
const PASSWORD_CHANGES: [WIN32_ERROR; 2] = [ERROR_PASSWORD_EXPIRED, ERROR_PASSWORD_MUST_CHANGE];

pub struct WindowsAuthenticator;

impl Authenticator for WindowsAuthenticator {
    fn verify(&self, user_name: &str, password: &str) -> Result<VerifiedAccount, AuthError> {
        let (user, domain) = split_user_name(user_name.trim());
        let domain = domain.map(HSTRING::from);
        let domain_parameter = domain.as_ref().map_or(PCWSTR::null(), |domain| PCWSTR(domain.as_ptr()));
        let mut token = HANDLE::default();
        let logon = unsafe {
            LogonUserW(
                &HSTRING::from(user),
                domain_parameter,
                &HSTRING::from(password),
                LOGON32_LOGON_INTERACTIVE,
                LOGON32_PROVIDER_DEFAULT,
                &mut token,
            )
        };
        if let Err(error) = logon {
            tracing::info!(user = user_name, %error, "LogonUser refused the sign-in");
            if REJECTIONS.iter().any(|rejection| error.code() == rejection.to_hresult()) {
                return Err(AuthError::Rejected);
            }
            if PASSWORD_CHANGES.iter().any(|change| error.code() == change.to_hresult()) {
                return Err(AuthError::PasswordChangeRequired);
            }
            return Err(AuthError::System(error.message()));
        }
        let token = unsafe { OwnedHandle::from_raw_handle(token.0) };
        let role = if is_administrator(&token)? { Role::Owner } else { Role::Controller };
        Ok(VerifiedAccount { name: user_name.trim().to_string(), role })
    }
}

/// Splits `DOMAIN\user` and `user@domain`. A user principal name carries
/// its domain, so `LogonUser` gets no separate domain. A plain name signs in
/// to a local account.
fn split_user_name(user_name: &str) -> (&str, Option<&str>) {
    if let Some((domain, user)) = user_name.split_once('\\') {
        return (user, Some(domain));
    }
    if user_name.contains('@') {
        return (user_name, None);
    }
    (user_name, Some("."))
}

fn is_administrator(token: &OwnedHandle) -> Result<bool, AuthError> {
    let handle = HANDLE(token.as_raw_handle());
    let system = |error: windows::core::Error| AuthError::System(error.message());
    let mut len = 0u32;
    let _ = unsafe { GetTokenInformation(handle, TokenGroups, None, 0, &mut len) };
    // A u64 buffer keeps the pointers inside TOKEN_GROUPS aligned.
    let mut buffer = vec![0u64; (len as usize).div_ceil(8)];
    unsafe { GetTokenInformation(handle, TokenGroups, Some(buffer.as_mut_ptr().cast()), len, &mut len) }
        .map_err(system)?;
    let groups = unsafe { &*(buffer.as_ptr() as *const TOKEN_GROUPS) };
    let groups = unsafe { std::slice::from_raw_parts(groups.Groups.as_ptr(), groups.GroupCount as usize) };

    let mut administrators = [0u8; MAX_SID_SIZE];
    let mut size = MAX_SID_SIZE as u32;
    let administrators_sid = PSID(administrators.as_mut_ptr().cast());
    unsafe { CreateWellKnownSid(WinBuiltinAdministratorsSid, None, Some(administrators_sid), &mut size) }
        .map_err(system)?;
    Ok(groups.iter().any(|group| unsafe { EqualSid(group.Sid, administrators_sid) }.is_ok()))
}
