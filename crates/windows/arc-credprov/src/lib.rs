// SPDX-License-Identifier: MPL-2.0

//! The DesktopArc credential provider, design document 06.
//!
//! LogonUI loads this DLL at the sign-in and lock screens once
//! `arc-host install --console-sign-in` registered it. The provider has no
//! tile of its own. It connects to the arc-host service, and when a session
//! asks to sign in an account, it offers one credential that LogonUI submits
//! on its own, and reports the result to the service.
//!
//! LogonUI calls the provider on one thread. The connection to the service
//! runs on a thread of its own, which tells LogonUI about a new credential
//! through an agile reference to LogonUI's events interface. A panic would
//! end LogonUI, so the code avoids every operation that can panic.

mod logon;
mod provider;
mod service;

use std::ffi::c_void;

use arc_ipc_win::console::PROVIDER_CLSID;
use windows::Win32::Foundation::{CLASS_E_CLASSNOTAVAILABLE, CLASS_E_NOAGGREGATION, S_FALSE};
use windows::Win32::System::Com::{IClassFactory, IClassFactory_Impl};
use windows::Win32::UI::Shell::ICredentialProvider;
use windows::core::{BOOL, GUID, HRESULT, IUnknown, Interface, Ref, implement};

use crate::provider::Provider;

#[implement(IClassFactory)]
struct Factory;

impl IClassFactory_Impl for Factory_Impl {
    fn CreateInstance(
        &self,
        outer: Ref<'_, IUnknown>,
        iid: *const GUID,
        object: *mut *mut c_void,
    ) -> windows::core::Result<()> {
        if outer.is_some() {
            return Err(CLASS_E_NOAGGREGATION.into());
        }
        let provider: ICredentialProvider = Provider::new()?.into();
        unsafe { provider.query(iid, object).ok() }
    }

    fn LockServer(&self, _lock: BOOL) -> windows::core::Result<()> {
        Ok(())
    }
}

/// COM asks the DLL for the class factory of the provider.
///
/// # Safety
///
/// COM passes valid pointers to the class ID, the interface ID, and the result.
#[unsafe(no_mangle)]
pub unsafe extern "system" fn DllGetClassObject(
    clsid: *const GUID,
    iid: *const GUID,
    object: *mut *mut c_void,
) -> HRESULT {
    if unsafe { *clsid } != PROVIDER_CLSID {
        return CLASS_E_CLASSNOTAVAILABLE;
    }
    let factory: IClassFactory = Factory.into();
    unsafe { factory.query(iid, object) }
}

/// The DLL stays loaded, since its connection thread may still be ending
/// when LogonUI releases the provider.
#[unsafe(no_mangle)]
pub extern "system" fn DllCanUnloadNow() -> HRESULT {
    S_FALSE
}
