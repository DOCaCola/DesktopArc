// SPDX-License-Identifier: MPL-2.0

//! The account as LogonUI submits it to the Negotiate package.

use arc_ipc_win::console::PROVIDER_CLSID;
use windows::Win32::Foundation::{E_OUTOFMEMORY, HANDLE, LUID};
use windows::Win32::Security::Authentication::Identity::{
    KERB_INTERACTIVE_LOGON, KERB_INTERACTIVE_UNLOCK_LOGON, KerbInteractiveLogon, KerbWorkstationUnlockLogon,
    LSA_STRING, LSA_UNICODE_STRING, LsaConnectUntrusted, LsaDeregisterLogonProcess, LsaLookupAuthenticationPackage,
};
use windows::Win32::System::Com::CoTaskMemAlloc;
use windows::Win32::System::SystemInformation::{ComputerNameNetBIOS, GetComputerNameExW};
use windows::Win32::UI::Shell::CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION;
use windows::core::{PSTR, PWSTR};

use crate::provider::Account;

/// Packs the account as `KERB_INTERACTIVE_UNLOCK_LOGON` in one buffer from
/// `CoTaskMemAlloc`, which LogonUI frees. The strings follow the structure,
/// and their pointers hold offsets from the buffer's start.
pub fn serialization(
    account: &Account,
    unlock: bool,
) -> windows::core::Result<CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION> {
    let (domain, user) = split(&account.user_name)?;
    let password: Vec<u16> = account.password.encode_utf16().collect();
    let header = size_of::<KERB_INTERACTIVE_UNLOCK_LOGON>();
    let size = header + 2 * (domain.len() + user.len() + password.len());
    let buffer = unsafe { CoTaskMemAlloc(size) }.cast::<u8>();
    if buffer.is_null() {
        return Err(E_OUTOFMEMORY.into());
    }
    let mut offset = header;
    let mut place = |text: &[u16]| {
        let bytes = 2 * text.len();
        unsafe { std::ptr::copy_nonoverlapping(text.as_ptr().cast::<u8>(), buffer.add(offset), bytes) };
        let string =
            LSA_UNICODE_STRING { Length: bytes as u16, MaximumLength: bytes as u16, Buffer: PWSTR(offset as *mut u16) };
        offset += bytes;
        string
    };
    let logon = KERB_INTERACTIVE_UNLOCK_LOGON {
        Logon: KERB_INTERACTIVE_LOGON {
            MessageType: if unlock { KerbWorkstationUnlockLogon } else { KerbInteractiveLogon },
            LogonDomainName: place(&domain),
            UserName: place(&user),
            Password: place(&password),
        },
        LogonId: LUID::default(),
    };
    unsafe { buffer.cast::<KERB_INTERACTIVE_UNLOCK_LOGON>().write_unaligned(logon) };
    Ok(CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION {
        ulAuthenticationPackage: negotiate_package()?,
        clsidCredentialProvider: PROVIDER_CLSID,
        cbSerialization: size as u32,
        rgbSerialization: buffer,
    })
}

/// The domain and the user name. `DOMAIN\name` names both, `name@domain`
/// leaves the domain to Windows, and a plain name is a local account.
fn split(user_name: &str) -> windows::core::Result<(Vec<u16>, Vec<u16>)> {
    let (domain, user) = match user_name.split_once('\\') {
        Some((domain, user)) => (domain.encode_utf16().collect(), user),
        None if user_name.contains('@') => (Vec::new(), user_name),
        None => (computer_name()?, user_name),
    };
    Ok((domain, user.encode_utf16().collect()))
}

fn computer_name() -> windows::core::Result<Vec<u16>> {
    let mut length = 0;
    let _ = unsafe { GetComputerNameExW(ComputerNameNetBIOS, None, &mut length) };
    let mut name = vec![0u16; length as usize];
    unsafe { GetComputerNameExW(ComputerNameNetBIOS, Some(PWSTR(name.as_mut_ptr())), &mut length)? };
    name.truncate(length as usize);
    Ok(name)
}

fn negotiate_package() -> windows::core::Result<u32> {
    let mut lsa = HANDLE::default();
    unsafe { LsaConnectUntrusted(&mut lsa).ok()? };
    let name = b"Negotiate";
    let package_name = LSA_STRING {
        Length: name.len() as u16,
        MaximumLength: name.len() as u16,
        Buffer: PSTR(name.as_ptr().cast_mut()),
    };
    let mut package = 0;
    let status = unsafe { LsaLookupAuthenticationPackage(lsa, &package_name, &mut package) };
    let _ = unsafe { LsaDeregisterLogonProcess(lsa) };
    status.ok()?;
    Ok(package)
}
