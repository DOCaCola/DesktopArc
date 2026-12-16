// SPDX-License-Identifier: MPL-2.0

//! VDD's settings file and device state, design document 03. The service
//! owns both because they need administrator rights. The agent changes the
//! topology from inside the console session.

use std::path::Path;

use arc_display_vdd::device::VddDevice;
use arc_display_vdd::settings::{Mode, VddSettings};
use arc_display_vdd::{DisplayError, SETTINGS_PATH};
use arc_proto::v1::VirtualDisplaySpec;
use arc_session::catalog::{self, GLOBAL_REFRESH_HZ, VddMode};

/// The monitor count and the mode catalog VDD runs with.
pub struct RunningVdd {
    monitor_count: u32,
    modes: Vec<VddMode>,
}

impl RunningVdd {
    /// The running adapter has a monitor and the mode for every display, and
    /// the modes of the sizes the client anticipates, so the topology changes
    /// without restarting it.
    pub fn serves(&self, specs: &[VirtualDisplaySpec], anticipated: &[VirtualDisplaySpec]) -> bool {
        specs.len() <= self.monitor_count as usize
            && specs.iter().chain(anticipated).all(|spec| self.modes.contains(&VddMode::of(spec)))
    }

    /// A single display at the largest running mode that fits within its
    /// requested size, or `None` when the request has several displays or no
    /// running mode fits.
    pub fn fit(&self, specs: &[VirtualDisplaySpec]) -> Option<Vec<VirtualDisplaySpec>> {
        let [spec] = specs else {
            return None;
        };
        let mode = catalog::largest_fitting(&self.modes, spec)?;
        Some(vec![VirtualDisplaySpec { width_px: mode.width, height_px: mode.height, ..*spec }])
    }
}

/// Writes the session's mode catalog and turns the device on. A device that
/// is already on goes off first, so VDD reads the new file when its adapter
/// starts again.
pub fn turn_on(device: &VddDevice, monitor_count: u32, modes: Vec<VddMode>) -> Result<RunningVdd, DisplayError> {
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
    device.enable()?;
    Ok(RunningVdd { monitor_count, modes })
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
