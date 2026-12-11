// SPDX-License-Identifier: MPL-2.0

//! VDD's settings file and device state, design document 03. The service
//! owns both because they need administrator rights. The agent changes the
//! topology from inside the console session.

use std::path::Path;

use arc_display_vdd::device::VddDevice;
use arc_display_vdd::settings::{Mode, VddSettings};
use arc_display_vdd::{DisplayError, SETTINGS_PATH};
use arc_session::catalog::{GLOBAL_REFRESH_HZ, VddMode};

/// Writes the session's mode catalog and turns the device on. A device that
/// is already on goes off first, so VDD reads the new file when its adapter
/// starts again.
pub fn turn_on(device: &VddDevice, monitor_count: u32, modes: &[VddMode]) -> Result<(), DisplayError> {
    let settings = VddSettings {
        monitor_count,
        gpu_friendly_name: "default".into(),
        global_refresh_hz: GLOBAL_REFRESH_HZ,
        modes: modes
            .iter()
            .map(|mode| Mode { width: mode.width, height: mode.height, refresh_hz: mode.refresh_hz })
            .collect(),
    };
    settings.write(Path::new(SETTINGS_PATH))?;
    if !device.is_disabled()? {
        device.disable()?;
    }
    device.enable()
}

/// Turns the device off, which removes every virtual monitor.
pub fn turn_off(device: &VddDevice) -> Result<(), DisplayError> {
    if device.is_disabled()? {
        return Ok(());
    }
    device.disable()
}

/// Turns VDD off when it is installed.
pub fn turn_off_vdd() -> Result<(), DisplayError> {
    match VddDevice::find()? {
        Some(device) => turn_off(&device),
        None => Ok(()),
    }
}
