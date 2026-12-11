// SPDX-License-Identifier: MPL-2.0

//! System changes for Setup, design document 14.
//!
//! `arc-host install` runs after Setup copied the files, on first install
//! and on every upgrade, and changes only what differs. `install-state.json`
//! records what DesktopArc changed, so `arc-host uninstall` reverses exactly
//! that. A failed step rolls back the steps this run completed for the first time.

use std::ffi::OsString;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

use anyhow::{Context, bail, ensure};
use arc_display_vdd::device::{self, VddDevice};
use arc_ipc_win::console::PROVIDER_CLSID;
use data_encoding::HEXLOWER;
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use windows::Win32::Foundation::{ERROR_FILE_NOT_FOUND, ERROR_SERVICE_DOES_NOT_EXIST};
use windows::Win32::System::Registry::{
    HKEY, HKEY_LOCAL_MACHINE, KEY_READ, REG_DWORD, REG_SZ, RRF_RT_REG_DWORD, RegCloseKey, RegDeleteKeyValueW,
    RegDeleteTreeW, RegGetValueW, RegOpenKeyExW, RegSetKeyValueW,
};
use windows::core::{HSTRING, PCWSTR};
use windows_service::service::{
    ServiceAccess, ServiceAction, ServiceActionType, ServiceErrorControl, ServiceFailureActions,
    ServiceFailureResetPeriod, ServiceInfo, ServiceStartType, ServiceState, ServiceType,
};
use windows_service::service_manager::{ServiceManager, ServiceManagerAccess};

use crate::config::HostConfig;
use crate::paths::Paths;
use crate::{firewall, service};

const POLICY_KEY: &str = r"SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System";
const SAS_VALUE: &str = "SoftwareSASGeneration";
/// Bit of `SoftwareSASGeneration` that lets services call `SendSAS`.
const SAS_SERVICES: u32 = 1;

const SERVICE_DISPLAY_NAME: &str = "DesktopArc Host";
const SERVICE_DESCRIPTION: &str = "Accepts DesktopArc remote desktop connections to this computer.";
const SERVICE_STOP_TIMEOUT: Duration = Duration::from_secs(30);

/// Where Windows looks for credential providers.
const CREDENTIAL_PROVIDERS_KEY: &str = r"SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers";
/// The credential provider's DLL, next to arc-host.exe.
const CREDENTIAL_PROVIDER_DLL: &str = "arc_credprov.dll";

pub struct VddPackage {
    pub directory: PathBuf,
    /// Pinned SHA-256 of the package in hex, see [`package_hash`].
    pub sha256: String,
}

pub struct InstallOptions {
    pub vdd: Option<VddPackage>,
    pub advertise: bool,
    /// Registers the credential provider that signs accounts in at the
    /// sign-in and lock screens for sessions, design document 06.
    pub console_sign_in: bool,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(default)]
struct InstallState {
    firewall_rules: Vec<String>,
    /// DesktopArc changed `SoftwareSASGeneration`, whose earlier value follows.
    sas_changed: bool,
    sas_previous: Option<u32>,
    /// DesktopArc created the VDD device node and added its driver package.
    vdd_installed_by_us: bool,
    /// Published name of the driver package, such as `oem12.inf`.
    vdd_published_inf: Option<String>,
    vdd_package_hash: Option<String>,
    service_installed: bool,
    credential_provider_registered: bool,
}

impl InstallState {
    fn load(path: &Path) -> anyhow::Result<InstallState> {
        match std::fs::read_to_string(path) {
            Ok(text) => Ok(serde_json::from_str(&text)?),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(InstallState::default()),
            Err(error) => Err(error.into()),
        }
    }

    fn save(&self, path: &Path) -> anyhow::Result<()> {
        let temporary = path.with_extension("json.tmp");
        std::fs::write(&temporary, serde_json::to_vec_pretty(self)?)?;
        std::fs::rename(&temporary, path)?;
        Ok(())
    }
}

pub fn install(paths: &Paths, options: &InstallOptions) -> anyhow::Result<()> {
    paths.prepare()?;
    let before = InstallState::load(&paths.install_state)?;
    let mut state = before.clone();
    let result = install_steps(paths, options, &mut state);
    if let Err(error) = &result {
        tracing::error!("install failed: {error:#}");
        roll_back(&before, &mut state);
    }
    state.save(&paths.install_state)?;
    result
}

fn install_steps(paths: &Paths, options: &InstallOptions, state: &mut InstallState) -> anyhow::Result<()> {
    let mut config = HostConfig::load(&paths.config)?;
    config.advertise = options.advertise;
    config.virtual_displays = options.vdd.is_some();
    config.save(&paths.config)?;

    tracing::info!("step: firewall rules");
    state.firewall_rules = firewall::add_rules(&std::env::current_exe()?, &config).context("firewall rules")?;

    tracing::info!("step: SAS policy");
    enable_sas(state).context("SAS policy")?;

    tracing::info!("step: VDD");
    match &options.vdd {
        Some(package) => install_vdd(package, state).context("VDD")?,
        None => remove_vdd(state).context("VDD removal")?,
    }

    tracing::info!("step: credential provider");
    if options.console_sign_in {
        register_credential_provider(state).context("credential provider")?;
    } else {
        unregister_credential_provider(state).context("credential provider removal")?;
    }

    tracing::info!("step: service");
    install_service(state).context("service")?;
    tracing::info!("install finished");
    Ok(())
}

/// Undoes the changes that this run made for the first time. Changes that
/// an earlier install made stay, so a failed upgrade leaves the host as it was.
fn roll_back(before: &InstallState, state: &mut InstallState) {
    tracing::info!("rolling back");
    if state.service_installed && !before.service_installed {
        report(remove_service(state), "service removal");
    }
    if state.credential_provider_registered && !before.credential_provider_registered {
        report(unregister_credential_provider(state), "credential provider removal");
    }
    if state.vdd_installed_by_us && !before.vdd_installed_by_us {
        report(remove_vdd(state), "VDD removal");
    }
    if state.sas_changed && !before.sas_changed {
        report(restore_sas(state), "SAS policy restore");
    }
    if !state.firewall_rules.is_empty() && before.firewall_rules.is_empty() {
        report(firewall::remove_rules(&firewall::RULE_NAMES).map_err(Into::into), "firewall rule removal");
        state.firewall_rules.clear();
    }
}

fn report(result: anyhow::Result<()>, step: &str) {
    if let Err(error) = result {
        tracing::error!("{step} failed: {error:#}");
    }
}

/// Reverses every step. Every step runs even when an earlier one fails, and
/// the errors are reported together.
pub fn uninstall(paths: &Paths) -> anyhow::Result<()> {
    let mut state = InstallState::load(&paths.install_state)?;
    let mut failures = Vec::new();
    let mut run = |result: anyhow::Result<()>, step: &str| {
        if let Err(error) = result {
            tracing::error!("{step} failed: {error:#}");
            failures.push(step.to_string());
        }
    };
    run(remove_service(&mut state), "service removal");
    run(unregister_credential_provider(&mut state), "credential provider removal");
    run(remove_vdd(&mut state), "VDD removal");
    run(restore_sas(&mut state), "SAS policy restore");
    run(firewall::remove_rules(&firewall::RULE_NAMES).map_err(Into::into), "firewall rule removal");
    state.firewall_rules.clear();
    state.save(&paths.install_state)?;
    if !failures.is_empty() {
        bail!("uninstall incomplete: {}", failures.join(", "));
    }
    tracing::info!("uninstall finished");
    Ok(())
}

/// `arc-host vdd add`, for the host settings.
pub fn add_vdd(paths: &Paths, package: &VddPackage) -> anyhow::Result<()> {
    let mut state = InstallState::load(&paths.install_state)?;
    let result = install_vdd(package, &mut state);
    state.save(&paths.install_state)?;
    result?;
    let mut config = HostConfig::load(&paths.config)?;
    config.virtual_displays = true;
    config.save(&paths.config)
}

/// `arc-host vdd remove`, for the host settings.
pub fn remove_vdd_command(paths: &Paths) -> anyhow::Result<()> {
    let mut state = InstallState::load(&paths.install_state)?;
    let result = remove_vdd(&mut state);
    state.save(&paths.install_state)?;
    result?;
    let mut config = HostConfig::load(&paths.config)?;
    config.virtual_displays = false;
    config.save(&paths.config)
}

fn enable_sas(state: &mut InstallState) -> anyhow::Result<()> {
    let previous = read_sas()?;
    let wanted = previous.unwrap_or(0) | SAS_SERVICES;
    if previous == Some(wanted) {
        return Ok(());
    }
    write_sas(wanted)?;
    if !state.sas_changed {
        state.sas_changed = true;
        state.sas_previous = previous;
    }
    Ok(())
}

fn restore_sas(state: &mut InstallState) -> anyhow::Result<()> {
    if !state.sas_changed {
        return Ok(());
    }
    match state.sas_previous {
        Some(value) => write_sas(value)?,
        None => unsafe {
            RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, &HSTRING::from(POLICY_KEY), &HSTRING::from(SAS_VALUE)).ok()?
        },
    }
    state.sas_changed = false;
    state.sas_previous = None;
    Ok(())
}

fn read_sas() -> anyhow::Result<Option<u32>> {
    let mut value = 0u32;
    let mut size = std::mem::size_of::<u32>() as u32;
    let result = unsafe {
        RegGetValueW(
            HKEY_LOCAL_MACHINE,
            &HSTRING::from(POLICY_KEY),
            &HSTRING::from(SAS_VALUE),
            RRF_RT_REG_DWORD,
            None,
            Some((&mut value as *mut u32).cast()),
            Some(&mut size),
        )
    };
    if result == ERROR_FILE_NOT_FOUND {
        return Ok(None);
    }
    result.ok()?;
    Ok(Some(value))
}

fn write_sas(value: u32) -> anyhow::Result<()> {
    unsafe {
        RegSetKeyValueW(
            HKEY_LOCAL_MACHINE,
            &HSTRING::from(POLICY_KEY),
            &HSTRING::from(SAS_VALUE),
            REG_DWORD.0,
            Some((&value as *const u32).cast()),
            std::mem::size_of::<u32>() as u32,
        )
        .ok()?;
    }
    Ok(())
}

/// The registry keys of the provider's COM class and of its entry among the credential providers.
fn credential_provider_keys() -> (String, String) {
    let clsid = format!("{{{PROVIDER_CLSID:?}}}");
    (format!(r"SOFTWARE\Classes\CLSID\{clsid}"), format!(r"{CREDENTIAL_PROVIDERS_KEY}\{clsid}"))
}

/// Whether the credential provider is registered, so the host offers sign-in at its sign-in screen.
pub fn credential_provider_registered() -> bool {
    let (_, provider_key) = credential_provider_keys();
    let mut key = HKEY::default();
    let result = unsafe { RegOpenKeyExW(HKEY_LOCAL_MACHINE, &HSTRING::from(provider_key), None, KEY_READ, &mut key) };
    if result.is_err() {
        return false;
    }
    let _ = unsafe { RegCloseKey(key) };
    true
}

/// Registers the DLL next to arc-host.exe as an in-process COM class and as a credential provider.
fn register_credential_provider(state: &mut InstallState) -> anyhow::Result<()> {
    let dll = std::env::current_exe()?.with_file_name(CREDENTIAL_PROVIDER_DLL);
    ensure!(dll.is_file(), "{} is missing", dll.display());
    let (class_key, provider_key) = credential_provider_keys();
    let server_key = format!(r"{class_key}\InprocServer32");
    set_string(&class_key, None, "DesktopArc sign-in")?;
    set_string(&server_key, None, &dll.to_string_lossy())?;
    set_string(&server_key, Some("ThreadingModel"), "Apartment")?;
    set_string(&provider_key, None, "DesktopArc")?;
    state.credential_provider_registered = true;
    Ok(())
}

fn unregister_credential_provider(state: &mut InstallState) -> anyhow::Result<()> {
    let (class_key, provider_key) = credential_provider_keys();
    for key in [provider_key, class_key] {
        let result = unsafe { RegDeleteTreeW(HKEY_LOCAL_MACHINE, &HSTRING::from(key)) };
        if result != ERROR_FILE_NOT_FOUND {
            result.ok()?;
        }
    }
    state.credential_provider_registered = false;
    Ok(())
}

/// Writes a string value below HKEY_LOCAL_MACHINE, the key's default value when `name` is None.
fn set_string(key: &str, name: Option<&str>, value: &str) -> anyhow::Result<()> {
    let data: Vec<u16> = value.encode_utf16().chain([0]).collect();
    let name = name.map(HSTRING::from);
    unsafe {
        RegSetKeyValueW(
            HKEY_LOCAL_MACHINE,
            &HSTRING::from(key),
            name.as_ref().map_or(PCWSTR::null(), |name| PCWSTR(name.as_ptr())),
            REG_SZ.0,
            Some(data.as_ptr().cast()),
            (data.len() * 2) as u32,
        )
        .ok()?;
    }
    Ok(())
}

/// SHA-256 over the package's files in name order. Each file contributes
/// its name, a zero byte, its length as a little-endian u64, and its bytes,
/// so no two different packages hash the same input.
fn package_hash(directory: &Path) -> anyhow::Result<String> {
    let mut files: Vec<PathBuf> =
        std::fs::read_dir(directory)?.map(|entry| entry.map(|entry| entry.path())).collect::<Result<_, _>>()?;
    files.retain(|path| path.is_file());
    files.sort();
    let mut hasher = Sha256::new();
    for path in &files {
        let name = path.file_name().expect("directory entries have names").to_string_lossy();
        let bytes = std::fs::read(path)?;
        hasher.update(name.as_bytes());
        hasher.update([0]);
        hasher.update((bytes.len() as u64).to_le_bytes());
        hasher.update(&bytes);
    }
    Ok(HEXLOWER.encode(&hasher.finalize()))
}

fn package_inf(directory: &Path) -> anyhow::Result<PathBuf> {
    for entry in std::fs::read_dir(directory)? {
        let path = entry?.path();
        if path.extension().is_some_and(|extension| extension.eq_ignore_ascii_case("inf")) {
            return Ok(path);
        }
    }
    bail!("no INF file in {}", directory.display())
}

/// Adds VDD, or upgrades the package when DesktopArc installed an older one.
/// A VDD that other software installed is shared and left as it is.
fn install_vdd(package: &VddPackage, state: &mut InstallState) -> anyhow::Result<()> {
    let hash = package_hash(&package.directory)?;
    ensure!(
        hash.eq_ignore_ascii_case(&package.sha256),
        "the VDD package hash {hash} does not match the pinned {}",
        package.sha256
    );
    let inf = package_inf(&package.directory)?;
    match VddDevice::find()? {
        Some(_) if !state.vdd_installed_by_us => {
            tracing::info!("VDD was installed by other software, DesktopArc shares it");
        }
        Some(existing) => {
            if state.vdd_package_hash.as_deref() == Some(hash.as_str()) {
                return Ok(());
            }
            let published = device::add_driver_package(&inf)?;
            device::update_driver(&inf)?;
            existing.disable()?;
            if let Some(old) = state.vdd_published_inf.replace(published.clone()).filter(|old| *old != published) {
                if let Err(error) = device::remove_driver_package(&old) {
                    tracing::warn!(%error, package = %old, "the older VDD package stays in the driver store");
                }
            }
            state.vdd_package_hash = Some(hash);
            tracing::info!(package = %published, "VDD upgraded");
        }
        None => {
            let published = device::add_driver_package(&inf)?;
            state.vdd_installed_by_us = true;
            state.vdd_published_inf = Some(published.clone());
            state.vdd_package_hash = Some(hash);
            device::create_device(&inf)?;
            tracing::info!(package = %published, "VDD installed and disabled until a session needs it");
        }
    }
    Ok(())
}

/// Removes VDD when DesktopArc installed it.
fn remove_vdd(state: &mut InstallState) -> anyhow::Result<()> {
    if !state.vdd_installed_by_us {
        return Ok(());
    }
    if VddDevice::find()?.is_some() {
        device::remove_device()?;
    }
    if let Some(published) = &state.vdd_published_inf {
        device::remove_driver_package(published)?;
    }
    state.vdd_installed_by_us = false;
    state.vdd_published_inf = None;
    state.vdd_package_hash = None;
    tracing::info!("VDD removed");
    Ok(())
}

fn service_missing(error: &windows_service::Error) -> bool {
    matches!(error, windows_service::Error::Winapi(io) if io.raw_os_error() == Some(ERROR_SERVICE_DOES_NOT_EXIST.0 as i32))
}

/// Registers the service as automatic under LocalSystem with restart
/// recovery, or updates an existing registration, and starts it.
fn install_service(state: &mut InstallState) -> anyhow::Result<()> {
    let manager = ServiceManager::local_computer(
        None::<&str>,
        ServiceManagerAccess::CONNECT | ServiceManagerAccess::CREATE_SERVICE,
    )?;
    let info = ServiceInfo {
        name: OsString::from(service::SERVICE_NAME),
        display_name: OsString::from(SERVICE_DISPLAY_NAME),
        service_type: ServiceType::OWN_PROCESS,
        start_type: ServiceStartType::AutoStart,
        error_control: ServiceErrorControl::Normal,
        executable_path: std::env::current_exe()?,
        launch_arguments: vec![OsString::from("run")],
        dependencies: Vec::new(),
        account_name: None,
        account_password: None,
    };
    let access = ServiceAccess::QUERY_STATUS | ServiceAccess::START | ServiceAccess::CHANGE_CONFIG;
    let service = match manager.open_service(service::SERVICE_NAME, access) {
        Ok(service) => {
            service.change_config(&info)?;
            service
        }
        Err(error) if service_missing(&error) => manager.create_service(&info, access)?,
        Err(error) => return Err(error.into()),
    };
    state.service_installed = true;
    service.set_description(SERVICE_DESCRIPTION)?;
    let restart = || ServiceAction { action_type: ServiceActionType::Restart, delay: Duration::from_secs(5) };
    service.update_failure_actions(ServiceFailureActions {
        reset_period: ServiceFailureResetPeriod::After(Duration::from_secs(24 * 60 * 60)),
        reboot_msg: None,
        command: None,
        actions: Some(vec![restart(), restart(), restart()]),
    })?;
    service.set_failure_actions_on_non_crash_failures(true)?;
    if service.query_status()?.current_state != ServiceState::Running {
        service.start::<&str>(&[])?;
    }
    Ok(())
}

/// Stops and deletes the service when it exists.
fn remove_service(state: &mut InstallState) -> anyhow::Result<()> {
    let manager = ServiceManager::local_computer(None::<&str>, ServiceManagerAccess::CONNECT)?;
    let access = ServiceAccess::QUERY_STATUS | ServiceAccess::STOP | ServiceAccess::DELETE;
    let service = match manager.open_service(service::SERVICE_NAME, access) {
        Ok(service) => service,
        Err(error) if service_missing(&error) => {
            state.service_installed = false;
            return Ok(());
        }
        Err(error) => return Err(error.into()),
    };
    if service.query_status()?.current_state != ServiceState::Stopped {
        service.stop()?;
        let deadline = Instant::now() + SERVICE_STOP_TIMEOUT;
        while service.query_status()?.current_state != ServiceState::Stopped {
            ensure!(
                Instant::now() < deadline,
                "the service did not stop within {} seconds",
                SERVICE_STOP_TIMEOUT.as_secs()
            );
            std::thread::sleep(Duration::from_millis(250));
        }
    }
    service.delete()?;
    state.service_installed = false;
    tracing::info!("service removed");
    Ok(())
}
