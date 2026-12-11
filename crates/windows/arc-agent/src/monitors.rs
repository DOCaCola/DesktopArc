// SPDX-License-Identifier: MPL-2.0

//! The active monitors in the forms the service and the injector use.

use arc_display_vdd::{DisplayError, Monitor, topology};
use arc_proto::v1::HostMonitor;
use windows::Win32::Foundation::RECT;

use crate::Shared;

pub fn current(shared: &Shared) -> Result<Vec<Monitor>, DisplayError> {
    let fragment = shared.vdd_fragment.lock().expect("VDD fragment lock").clone();
    topology::monitors(fragment.as_deref())
}

/// Monitors as the protocol lists them. The index is the position in the list.
pub fn to_host(monitors: &[Monitor]) -> Vec<HostMonitor> {
    monitors
        .iter()
        .enumerate()
        .map(|(index, monitor)| HostMonitor {
            index: index as u32,
            device_name: monitor.device_name.clone(),
            friendly_name: monitor.friendly_name.clone(),
            width_px: monitor.width,
            height_px: monitor.height,
            refresh_mhz: monitor.refresh_mhz,
            scale_percent: monitor.scale_percent,
            x: monitor.x,
            y: monitor.y,
            primary: monitor.primary,
            is_virtual: monitor.is_virtual,
        })
        .collect()
}

/// The monitor's rectangle on the virtual desktop.
pub fn rect(monitor: &Monitor) -> RECT {
    RECT {
        left: monitor.x,
        top: monitor.y,
        right: monitor.x + monitor.width as i32,
        bottom: monitor.y + monitor.height as i32,
    }
}
