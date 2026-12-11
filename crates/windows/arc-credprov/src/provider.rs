// SPDX-License-Identifier: MPL-2.0

//! The provider and its one credential.

use std::cell::RefCell;
use std::sync::{Arc, Mutex, MutexGuard, PoisonError};

use windows::Win32::Foundation::{E_INVALIDARG, E_NOTIMPL, E_OUTOFMEMORY, NTSTATUS};
use windows::Win32::Graphics::Gdi::HBITMAP;
use windows::Win32::Security::Authentication::Identity::LsaNtStatusToWinError;
use windows::Win32::System::Com::CoTaskMemAlloc;
use windows::Win32::System::Threading::{ResetEvent, SetEvent};
use windows::Win32::UI::Shell::{
    CPFIS_NONE, CPFS_DISPLAY_IN_BOTH, CPFT_LARGE_TEXT, CPGSR_NO_CREDENTIAL_FINISHED, CPGSR_NO_CREDENTIAL_NOT_FINISHED,
    CPGSR_RETURN_CREDENTIAL_FINISHED, CPUS_LOGON, CPUS_UNLOCK_WORKSTATION,
    CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION, CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR,
    CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE, CREDENTIAL_PROVIDER_FIELD_STATE,
    CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE, CREDENTIAL_PROVIDER_NO_DEFAULT, CREDENTIAL_PROVIDER_STATUS_ICON,
    CREDENTIAL_PROVIDER_USAGE_SCENARIO, ICredentialProvider, ICredentialProvider_Impl, ICredentialProviderCredential,
    ICredentialProviderCredential_Impl, ICredentialProviderCredentialEvents, ICredentialProviderEvents, SHStrDupW,
};
use windows::core::{AgileReference, BOOL, GUID, HRESULT, PCWSTR, PWSTR, Ref, implement, w};

use crate::logon;
use crate::service::{Connection, Event};

/// The text of the credential's one field.
const LABEL: PCWSTR = w!("DesktopArc");

/// An account a session asked to sign in.
pub struct Account {
    pub user_name: String,
    pub password: String,
}

/// What the provider, its credential, and the connection thread share.
pub struct Shared {
    /// The account LogonUI gets next, until it takes it for submission.
    pending: Mutex<Option<Account>>,
    /// The result of the submitted account, as LogonUI reported it.
    result: Mutex<Option<(bool, String)>>,
    /// Set when `result` holds a result.
    pub result_ready: Event,
    scenario: Mutex<CREDENTIAL_PROVIDER_USAGE_SCENARIO>,
}

impl Shared {
    /// Offers the account to LogonUI and forgets an earlier result.
    pub fn offer(&self, account: Account) {
        *lock(&self.result) = None;
        let _ = unsafe { ResetEvent(self.result_ready.handle()) };
        *lock(&self.pending) = Some(account);
    }

    /// Withdraws an account that LogonUI did not take.
    pub fn withdraw(&self) {
        lock(&self.pending).take();
    }

    pub fn take_result(&self) -> Option<(bool, String)> {
        lock(&self.result).take()
    }

    fn report(&self, signed_in: bool, message: String) {
        *lock(&self.result) = Some((signed_in, message));
        let _ = unsafe { SetEvent(self.result_ready.handle()) };
    }
}

/// Locks without regard to poisoning, which only a panic causes, and a
/// panic ends LogonUI before anyone could see the poisoned state.
fn lock<T>(mutex: &Mutex<T>) -> MutexGuard<'_, T> {
    mutex.lock().unwrap_or_else(PoisonError::into_inner)
}

#[implement(ICredentialProvider)]
pub struct Provider {
    shared: Arc<Shared>,
    credential: ICredentialProviderCredential,
    connection: RefCell<Option<Connection>>,
}

impl Provider {
    pub fn new() -> windows::core::Result<Provider> {
        let shared = Arc::new(Shared {
            pending: Mutex::new(None),
            result: Mutex::new(None),
            result_ready: Event::new()?,
            scenario: Mutex::new(CPUS_LOGON),
        });
        let credential = Credential { shared: shared.clone() }.into();
        Ok(Provider { shared, credential, connection: RefCell::new(None) })
    }
}

impl ICredentialProvider_Impl for Provider_Impl {
    fn SetUsageScenario(&self, scenario: CREDENTIAL_PROVIDER_USAGE_SCENARIO, _flags: u32) -> windows::core::Result<()> {
        if scenario != CPUS_LOGON && scenario != CPUS_UNLOCK_WORKSTATION {
            return Err(E_NOTIMPL.into());
        }
        *lock(&self.shared.scenario) = scenario;
        Ok(())
    }

    fn SetSerialization(
        &self,
        _serialization: *const CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION,
    ) -> windows::core::Result<()> {
        Err(E_NOTIMPL.into())
    }

    fn Advise(&self, events: Ref<'_, ICredentialProviderEvents>, context: usize) -> windows::core::Result<()> {
        let events = AgileReference::new(events.ok()?)?;
        let connection = Connection::start(self.shared.clone(), events, context)?;
        if let Some(earlier) = self.connection.replace(Some(connection)) {
            earlier.stop();
        }
        Ok(())
    }

    fn UnAdvise(&self) -> windows::core::Result<()> {
        if let Some(connection) = self.connection.take() {
            connection.stop();
        }
        self.shared.withdraw();
        Ok(())
    }

    fn GetFieldDescriptorCount(&self) -> windows::core::Result<u32> {
        Ok(1)
    }

    fn GetFieldDescriptorAt(&self, index: u32) -> windows::core::Result<*mut CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR> {
        if index != 0 {
            return Err(E_INVALIDARG.into());
        }
        let descriptor = unsafe { CoTaskMemAlloc(size_of::<CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR>()) }
            .cast::<CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR>();
        if descriptor.is_null() {
            return Err(E_OUTOFMEMORY.into());
        }
        let label = unsafe { SHStrDupW(LABEL)? };
        unsafe {
            descriptor.write(CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR {
                dwFieldID: 0,
                cpft: CPFT_LARGE_TEXT,
                pszLabel: label,
                guidFieldType: GUID::zeroed(),
            })
        };
        Ok(descriptor)
    }

    /// One credential that signs in on its own while an account waits, none otherwise.
    fn GetCredentialCount(
        &self,
        count: *mut u32,
        default: *mut u32,
        auto_logon: *mut BOOL,
    ) -> windows::core::Result<()> {
        let waiting = lock(&self.shared.pending).is_some();
        unsafe {
            *count = u32::from(waiting);
            *default = if waiting { 0 } else { CREDENTIAL_PROVIDER_NO_DEFAULT };
            *auto_logon = waiting.into();
        }
        Ok(())
    }

    fn GetCredentialAt(&self, index: u32) -> windows::core::Result<ICredentialProviderCredential> {
        if index != 0 {
            return Err(E_INVALIDARG.into());
        }
        Ok(self.credential.clone())
    }
}

#[implement(ICredentialProviderCredential)]
struct Credential {
    shared: Arc<Shared>,
}

impl ICredentialProviderCredential_Impl for Credential_Impl {
    fn Advise(&self, _events: Ref<'_, ICredentialProviderCredentialEvents>) -> windows::core::Result<()> {
        Ok(())
    }

    fn UnAdvise(&self) -> windows::core::Result<()> {
        Ok(())
    }

    /// Selecting the credential submits it.
    fn SetSelected(&self) -> windows::core::Result<BOOL> {
        Ok(true.into())
    }

    fn SetDeselected(&self) -> windows::core::Result<()> {
        Ok(())
    }

    fn GetFieldState(
        &self,
        _field: u32,
        state: *mut CREDENTIAL_PROVIDER_FIELD_STATE,
        interactive: *mut CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE,
    ) -> windows::core::Result<()> {
        unsafe {
            *state = CPFS_DISPLAY_IN_BOTH;
            *interactive = CPFIS_NONE;
        }
        Ok(())
    }

    fn GetStringValue(&self, _field: u32) -> windows::core::Result<PWSTR> {
        unsafe { SHStrDupW(LABEL) }
    }

    fn GetBitmapValue(&self, _field: u32) -> windows::core::Result<HBITMAP> {
        Err(E_NOTIMPL.into())
    }

    fn GetCheckboxValue(&self, _field: u32, _checked: *mut BOOL, _label: *mut PWSTR) -> windows::core::Result<()> {
        Err(E_NOTIMPL.into())
    }

    fn GetSubmitButtonValue(&self, _field: u32) -> windows::core::Result<u32> {
        Err(E_NOTIMPL.into())
    }

    fn GetComboBoxValueCount(&self, _field: u32, _items: *mut u32, _selected: *mut u32) -> windows::core::Result<()> {
        Err(E_NOTIMPL.into())
    }

    fn GetComboBoxValueAt(&self, _field: u32, _item: u32) -> windows::core::Result<PWSTR> {
        Err(E_NOTIMPL.into())
    }

    fn SetStringValue(&self, _field: u32, _value: &PCWSTR) -> windows::core::Result<()> {
        Err(E_NOTIMPL.into())
    }

    fn SetCheckboxValue(&self, _field: u32, _checked: BOOL) -> windows::core::Result<()> {
        Err(E_NOTIMPL.into())
    }

    fn SetComboBoxSelectedValue(&self, _field: u32, _selected: u32) -> windows::core::Result<()> {
        Err(E_NOTIMPL.into())
    }

    fn CommandLinkClicked(&self, _field: u32) -> windows::core::Result<()> {
        Err(E_NOTIMPL.into())
    }

    /// Packs the waiting account for LogonUI, once.
    fn GetSerialization(
        &self,
        response: *mut CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE,
        serialization: *mut CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION,
        _status_text: *mut PWSTR,
        _status_icon: *mut CREDENTIAL_PROVIDER_STATUS_ICON,
    ) -> windows::core::Result<()> {
        let Some(account) = lock(&self.shared.pending).take() else {
            unsafe { *response = CPGSR_NO_CREDENTIAL_NOT_FINISHED };
            return Ok(());
        };
        let unlock = *lock(&self.shared.scenario) == CPUS_UNLOCK_WORKSTATION;
        match logon::serialization(&account, unlock) {
            Ok(packed) => unsafe {
                *serialization = packed;
                *response = CPGSR_RETURN_CREDENTIAL_FINISHED;
            },
            Err(error) => {
                self.shared.report(false, format!("the account could not be packed for Windows: {}", error.message()));
                unsafe { *response = CPGSR_NO_CREDENTIAL_FINISHED };
            }
        }
        Ok(())
    }

    fn ReportResult(
        &self,
        status: NTSTATUS,
        _substatus: NTSTATUS,
        _status_text: *mut PWSTR,
        _status_icon: *mut CREDENTIAL_PROVIDER_STATUS_ICON,
    ) -> windows::core::Result<()> {
        let message = if status.is_ok() {
            String::new()
        } else {
            let code = unsafe { LsaNtStatusToWinError(status) };
            windows::core::Error::from_hresult(HRESULT::from_win32(code)).message()
        };
        self.shared.report(status.is_ok(), message);
        Ok(())
    }
}
