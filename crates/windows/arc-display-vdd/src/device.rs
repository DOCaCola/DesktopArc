// SPDX-License-Identifier: MPL-2.0

//! VDD's device node through SetupAPI.

use std::path::Path;

use windows::Win32::Devices::DeviceAndDriverInstallation::{
    CM_DEVNODE_STATUS_FLAGS, CM_Get_DevNode_Status, CM_PROB, CM_PROB_DISABLED, CR_SUCCESS, DICD_GENERATE_ID,
    DICS_DISABLE, DICS_ENABLE, DICS_FLAG_GLOBAL, DIF_PROPERTYCHANGE, DIF_REGISTERDEVICE, DIF_REMOVE,
    GUID_DEVCLASS_DISPLAY, HDEVINFO, INSTALLFLAG_FORCE, SETUP_DI_GET_CLASS_DEVS_FLAGS, SETUP_DI_STATE_CHANGE,
    SP_CLASSINSTALL_HEADER, SP_COPY_STYLE, SP_DEVINFO_DATA, SP_PROPCHANGE_PARAMS, SPDRP_HARDWAREID, SPOST_PATH,
    SUOI_FORCEDELETE, SetupCopyOEMInfW, SetupDiCallClassInstaller, SetupDiCreateDeviceInfoList,
    SetupDiCreateDeviceInfoW, SetupDiDestroyDeviceInfoList, SetupDiEnumDeviceInfo, SetupDiGetClassDevsW,
    SetupDiGetDeviceInstanceIdW, SetupDiGetDeviceRegistryPropertyW, SetupDiSetClassInstallParamsW,
    SetupDiSetDeviceRegistryPropertyW, SetupUninstallOEMInfW, UpdateDriverForPlugAndPlayDevicesW,
};
use windows::core::{HSTRING, PCWSTR};

use crate::{DisplayError, HARDWARE_ID};

/// A device information set that is destroyed on drop.
struct DeviceSet(HDEVINFO);

impl Drop for DeviceSet {
    fn drop(&mut self) {
        unsafe {
            let _ = SetupDiDestroyDeviceInfoList(self.0);
        }
    }
}

/// VDD's device node.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct VddDevice {
    pub instance_id: String,
}

impl VddDevice {
    /// Finds the device node by its hardware ID, enabled or disabled.
    pub fn find() -> Result<Option<VddDevice>, DisplayError> {
        let set = display_devices()?;
        Ok(find_in(&set)?.map(|(_, instance_id)| VddDevice { instance_id }))
    }

    /// Whether Windows has the device disabled.
    pub fn is_disabled(&self) -> Result<bool, DisplayError> {
        let set = display_devices()?;
        let (data, _) = find_in(&set)?.ok_or(DisplayError::NoDevice)?;
        let mut status = CM_DEVNODE_STATUS_FLAGS(0);
        let mut problem = CM_PROB(0);
        let result = unsafe { CM_Get_DevNode_Status(&mut status, &mut problem, data.DevInst, 0) };
        Ok(result == CR_SUCCESS && problem == CM_PROB_DISABLED)
    }

    pub fn enable(&self) -> Result<(), DisplayError> {
        set_state(DICS_ENABLE)
    }

    /// Disabling removes every virtual monitor.
    pub fn disable(&self) -> Result<(), DisplayError> {
        set_state(DICS_DISABLE)
    }

    /// Path fragment of the device's adapter in display configuration device
    /// paths, such as `ROOT#DISPLAY#0000`.
    pub fn adapter_path_fragment(&self) -> String {
        self.instance_id.replace('\\', "#").to_ascii_uppercase()
    }
}

/// Adds the driver package to the driver store and returns its published
/// name, such as `oem12.inf`, which removal needs later.
pub fn add_driver_package(inf: &Path) -> Result<String, DisplayError> {
    let mut destination = vec![0u16; 260];
    unsafe {
        SetupCopyOEMInfW(
            &HSTRING::from(inf.as_os_str()),
            PCWSTR::null(),
            SPOST_PATH,
            SP_COPY_STYLE(0),
            Some(&mut destination),
            None,
            None,
        )?;
    }
    let end = destination.iter().position(|&unit| unit == 0).unwrap_or(destination.len());
    let path = String::from_utf16_lossy(&destination[..end]);
    let published = Path::new(&path).file_name().map(|name| name.to_string_lossy().into_owned()).unwrap_or(path);
    Ok(published)
}

/// Removes a driver package that DesktopArc added.
pub fn remove_driver_package(published_name: &str) -> Result<(), DisplayError> {
    unsafe { SetupUninstallOEMInfW(&HSTRING::from(published_name), SUOI_FORCEDELETE, None).ok()? };
    Ok(())
}

/// Creates the root-enumerated device node, installs the driver on it, and
/// leaves it disabled, design document 03.
pub fn create_device(inf: &Path) -> Result<VddDevice, DisplayError> {
    unsafe {
        let set = DeviceSet(SetupDiCreateDeviceInfoList(Some(&GUID_DEVCLASS_DISPLAY), None)?);
        let mut data = SP_DEVINFO_DATA { cbSize: std::mem::size_of::<SP_DEVINFO_DATA>() as u32, ..Default::default() };
        SetupDiCreateDeviceInfoW(
            set.0,
            &HSTRING::from("Display"),
            &GUID_DEVCLASS_DISPLAY,
            PCWSTR::null(),
            None,
            DICD_GENERATE_ID,
            Some(&mut data),
        )?;
        let hardware_ids: Vec<u8> = HARDWARE_ID.encode_utf16().chain([0, 0]).flat_map(u16::to_le_bytes).collect();
        SetupDiSetDeviceRegistryPropertyW(set.0, &mut data, SPDRP_HARDWAREID, Some(&hardware_ids))?;
        SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set.0, Some(&data))?;
    }
    update_driver(inf)?;
    let device = VddDevice::find()?.ok_or(DisplayError::NoDevice)?;
    device.disable()?;
    Ok(device)
}

/// Installs the driver from `inf` on the device node, for a new device and
/// for an upgrade to a newer package.
pub fn update_driver(inf: &Path) -> Result<(), DisplayError> {
    unsafe {
        UpdateDriverForPlugAndPlayDevicesW(
            None,
            &HSTRING::from(HARDWARE_ID),
            &HSTRING::from(inf.as_os_str()),
            INSTALLFLAG_FORCE,
            None,
        )?;
    }
    Ok(())
}

/// Removes the device node.
pub fn remove_device() -> Result<(), DisplayError> {
    let set = display_devices()?;
    let (data, _) = find_in(&set)?.ok_or(DisplayError::NoDevice)?;
    unsafe { SetupDiCallClassInstaller(DIF_REMOVE, set.0, Some(&data))? };
    Ok(())
}

fn display_devices() -> Result<DeviceSet, DisplayError> {
    let set = unsafe {
        SetupDiGetClassDevsW(Some(&GUID_DEVCLASS_DISPLAY), PCWSTR::null(), None, SETUP_DI_GET_CLASS_DEVS_FLAGS(0))?
    };
    Ok(DeviceSet(set))
}

fn find_in(set: &DeviceSet) -> Result<Option<(SP_DEVINFO_DATA, String)>, DisplayError> {
    for index in 0.. {
        let mut data = SP_DEVINFO_DATA { cbSize: std::mem::size_of::<SP_DEVINFO_DATA>() as u32, ..Default::default() };
        if unsafe { SetupDiEnumDeviceInfo(set.0, index, &mut data) }.is_err() {
            break;
        }
        if hardware_ids(set, &data).iter().any(|id| id.eq_ignore_ascii_case(HARDWARE_ID)) {
            return Ok(Some((data, instance_id(set, &data)?)));
        }
    }
    Ok(None)
}

fn hardware_ids(set: &DeviceSet, data: &SP_DEVINFO_DATA) -> Vec<String> {
    let mut buffer = vec![0u8; 1024];
    let mut required = 0u32;
    let result = unsafe {
        SetupDiGetDeviceRegistryPropertyW(set.0, data, SPDRP_HARDWAREID, None, Some(&mut buffer), Some(&mut required))
    };
    if result.is_err() {
        return Vec::new();
    }
    let units: Vec<u16> =
        buffer[..required as usize].chunks_exact(2).map(|pair| u16::from_le_bytes([pair[0], pair[1]])).collect();
    units.split(|&unit| unit == 0).filter(|id| !id.is_empty()).map(String::from_utf16_lossy).collect()
}

fn instance_id(set: &DeviceSet, data: &SP_DEVINFO_DATA) -> Result<String, DisplayError> {
    let mut buffer = vec![0u16; 512];
    let mut required = 0u32;
    unsafe { SetupDiGetDeviceInstanceIdW(set.0, data, Some(&mut buffer), Some(&mut required))? };
    let end = buffer.iter().position(|&unit| unit == 0).unwrap_or(buffer.len());
    Ok(String::from_utf16_lossy(&buffer[..end]))
}

fn set_state(state: SETUP_DI_STATE_CHANGE) -> Result<(), DisplayError> {
    let set = display_devices()?;
    let (data, _) = find_in(&set)?.ok_or(DisplayError::NoDevice)?;
    let params = SP_PROPCHANGE_PARAMS {
        ClassInstallHeader: SP_CLASSINSTALL_HEADER {
            cbSize: std::mem::size_of::<SP_CLASSINSTALL_HEADER>() as u32,
            InstallFunction: DIF_PROPERTYCHANGE,
        },
        StateChange: state,
        Scope: DICS_FLAG_GLOBAL,
        HwProfile: 0,
    };
    unsafe {
        SetupDiSetClassInstallParamsW(
            set.0,
            Some(&data),
            Some(&params.ClassInstallHeader),
            std::mem::size_of::<SP_PROPCHANGE_PARAMS>() as u32,
        )?;
        SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, set.0, Some(&data))?;
    }
    Ok(())
}
