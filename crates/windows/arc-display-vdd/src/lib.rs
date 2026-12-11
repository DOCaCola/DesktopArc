// SPDX-License-Identifier: MPL-2.0

//! VDD control and the display topology, design document 03.
//!
//! The service owns VDD's settings file and device node, which need
//! administrator rights. The agent applies the topology from inside the
//! console session, because the display configuration calls act on the
//! caller's session.

pub mod device;
pub mod pipe;
pub mod settings;
pub mod topology;

/// Hardware ID of VDD's root-enumerated device node.
pub const HARDWARE_ID: &str = r"Root\MttVDD";

/// VDD's settings file. The path is fixed in the driver.
pub const SETTINGS_PATH: &str = r"C:\VirtualDisplayDriver\vdd_settings.xml";

/// VDD's command pipe.
pub const PIPE_NAME: &str = r"\\.\pipe\MTTVirtualDisplayPipe";

#[derive(Debug, thiserror::Error)]
pub enum DisplayError {
    #[error("Windows call failed: {0}")]
    Windows(#[from] windows::core::Error),
    #[error("I/O failed: {0}")]
    Io(#[from] std::io::Error),
    #[error("the VDD device node is missing")]
    NoDevice,
    #[error("VDD answered {0:?}")]
    PipeAnswer(String),
    #[error("the restore file does not parse: {0}")]
    RestoreFile(String),
    #[error("{0} virtual monitors did not arrive in time")]
    MonitorsMissing(usize),
    #[error("{0} virtual monitors left the display topology right after it changed, as another program set it back")]
    TopologyReverted(usize),
    #[error("ChangeDisplaySettingsEx failed with {0}")]
    ModeChange(i32),
}

/// A monitor in the active display topology.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Monitor {
    /// GDI device name such as `\\.\DISPLAY1`.
    pub device_name: String,
    pub friendly_name: String,
    pub width: u32,
    pub height: u32,
    pub refresh_mhz: u32,
    pub scale_percent: u32,
    pub x: i32,
    pub y: i32,
    pub primary: bool,
    pub is_virtual: bool,
}
