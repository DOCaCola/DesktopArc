// SPDX-License-Identifier: MPL-2.0

//! Host settings in `host.toml`. A missing file means the defaults.

use std::ops::RangeInclusive;
use std::path::Path;
use std::time::Duration;

use arc_broker_proto::ConnectionMode;
use arc_proto::v1::{ClipboardSettings, SignInMethod};
use serde::{Deserialize, Serialize};

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(default)]
pub struct HostConfig {
    /// Name clients show for this host. Empty uses the computer name.
    pub display_name: String,
    pub signaling_port: u16,
    pub ice_port_first: u16,
    pub ice_port_last: u16,
    /// Local network advertising, design document 15.
    pub advertise: bool,
    pub sign_in_host_account: bool,
    pub sign_in_paired_device: bool,
    /// Lets a client without an account ask the person signed in at the
    /// console to allow its session, design document 06.
    pub attended_approval: bool,
    /// Lets a client join the running session of another client, up to
    /// four clients, design document 18. Off answers every second client
    /// with busy.
    pub session_joining: bool,
    pub clipboard_to_client: bool,
    pub clipboard_from_client: bool,
    pub clipboard_max_format_bytes: u64,
    /// Copies content that password managers mark as sensitive.
    pub clipboard_sync_sensitive: bool,
    /// Offers virtual displays only mode when VDD is installed.
    pub virtual_displays: bool,
    /// Keeps virtual displays after a session when its client asks, until
    /// a later session asks for another layout or someone here presses the
    /// restore shortcut. Off turns the monitors back on after every session.
    pub keep_virtual_displays: bool,
    /// Clients pick the video codec among the codecs this host encodes. Off
    /// picks AV1, HEVC, and H.264 in that order for every client.
    pub clients_choose_codec: bool,
    /// Virtual keys of the local restore shortcut, Ctrl+Alt+Shift+F12 by default.
    pub restore_shortcut: Vec<u32>,
    /// Cisco's OpenH264 binary. Empty when it is not installed.
    pub openh264_path: String,
    /// Render endpoint ID of the device that carries the client microphone,
    /// for cables the agent does not recognize. Empty uses a VB-CABLE that
    /// the agent finds, design document 13.
    pub microphone_endpoint_id: String,
    /// Ends a session after this many minutes without keyboard, mouse, or
    /// controller input from it, with a warning a minute ahead. Sessions
    /// that may not control the host have no idle timeout. 0 turns it off.
    pub idle_timeout_minutes: u32,
    /// Ends a session this many minutes after its sign-in, with a warning a
    /// minute ahead. A resumed session keeps its first sign-in time. 0 turns
    /// it off.
    pub session_time_limit_minutes: u32,
    /// Refuses new sessions while someone used this computer's own keyboard
    /// or mouse within this many seconds. 0 turns the check off.
    pub local_use_refusal_seconds: u32,
    /// Directions in which files travel, design document 16.
    pub file_transfer: FileTransferDirections,
    /// The largest transfer in bytes, 0 for no limit.
    pub file_transfer_max_bytes: u64,
    /// The broker of the host's account, design document 19, with a
    /// `#sha256=` pin for a self-signed certificate. Empty without an
    /// account. `arc-host enroll` sets it.
    pub broker_url: String,
    /// The ID the broker gave the host at enrollment.
    pub broker_device_id: String,
    /// The account's email address, for the host settings.
    pub broker_account: String,
    /// The candidates brokered sessions use. Relay only never offers the
    /// host's addresses.
    pub connection_mode: ConnectionMode,
    /// HTTP proxy for the broker and for TURN over TCP and TLS, such as
    /// `http://proxy.example.com:8080`. Empty uses the WinHTTP settings
    /// with automatic proxy detection.
    pub proxy_url: String,
    /// Presence tells the account's clients the names of the people in the
    /// session. Off sends only their number.
    pub presence_names: bool,
    /// Brokered sessions ask the router for a mapping of the ICE port
    /// through PCP, NAT-PMP, or UPnP IGD, design document 05.
    pub port_mapping: bool,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum FileTransferDirections {
    Off,
    ClientToHost,
    HostToClient,
    #[default]
    Both,
}

impl Default for HostConfig {
    fn default() -> HostConfig {
        HostConfig {
            display_name: String::new(),
            signaling_port: arc_proto::DEFAULT_SIGNALING_PORT,
            ice_port_first: *arc_proto::DEFAULT_ICE_PORTS.start(),
            ice_port_last: *arc_proto::DEFAULT_ICE_PORTS.end(),
            advertise: true,
            sign_in_host_account: true,
            sign_in_paired_device: true,
            attended_approval: true,
            session_joining: true,
            clipboard_to_client: true,
            clipboard_from_client: true,
            clipboard_max_format_bytes: 32 * 1024 * 1024,
            clipboard_sync_sensitive: false,
            virtual_displays: true,
            keep_virtual_displays: true,
            clients_choose_codec: true,
            restore_shortcut: vec![0x11, 0x12, 0x10, 0x7B],
            openh264_path: String::new(),
            microphone_endpoint_id: String::new(),
            idle_timeout_minutes: 0,
            session_time_limit_minutes: 0,
            local_use_refusal_seconds: 0,
            file_transfer: FileTransferDirections::Both,
            file_transfer_max_bytes: 0,
            broker_url: String::new(),
            broker_device_id: String::new(),
            broker_account: String::new(),
            connection_mode: ConnectionMode::Automatic,
            proxy_url: String::new(),
            presence_names: true,
            port_mapping: true,
        }
    }
}

impl HostConfig {
    pub fn load(path: &Path) -> anyhow::Result<HostConfig> {
        match std::fs::read_to_string(path) {
            Ok(text) => Ok(toml::from_str(&text)?),
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => Ok(HostConfig::default()),
            Err(error) => Err(error.into()),
        }
    }

    pub fn save(&self, path: &Path) -> anyhow::Result<()> {
        let temporary = path.with_extension("toml.tmp");
        std::fs::write(&temporary, toml::to_string_pretty(self)?)?;
        std::fs::rename(&temporary, path)?;
        Ok(())
    }

    pub fn ice_ports(&self) -> RangeInclusive<u16> {
        self.ice_port_first..=self.ice_port_last
    }

    pub fn sign_in_methods(&self) -> Vec<SignInMethod> {
        let mut methods = Vec::new();
        if self.sign_in_host_account {
            methods.push(SignInMethod::HostAccount);
        }
        if self.sign_in_paired_device {
            methods.push(SignInMethod::PairedDevice);
        }
        if self.attended_approval {
            methods.push(SignInMethod::AttendedApproval);
        }
        methods
    }

    /// Clipboard settings for the agent. Sharing runs only while the session may control the host.
    pub fn clipboard_settings(&self, sharing: bool) -> ClipboardSettings {
        ClipboardSettings {
            to_client: sharing && self.clipboard_to_client,
            from_client: sharing && self.clipboard_from_client,
            max_format_bytes: self.clipboard_max_format_bytes,
            sync_sensitive: self.clipboard_sync_sensitive,
        }
    }

    pub fn openh264(&self) -> Option<std::path::PathBuf> {
        (!self.openh264_path.is_empty()).then(|| std::path::PathBuf::from(&self.openh264_path))
    }

    pub fn microphone_endpoint(&self) -> Option<String> {
        (!self.microphone_endpoint_id.is_empty()).then(|| self.microphone_endpoint_id.clone())
    }

    pub fn idle_timeout(&self) -> Option<Duration> {
        minutes(self.idle_timeout_minutes)
    }

    pub fn session_time_limit(&self) -> Option<Duration> {
        minutes(self.session_time_limit_minutes)
    }

    pub fn receives_files(&self) -> bool {
        matches!(self.file_transfer, FileTransferDirections::ClientToHost | FileTransferDirections::Both)
    }

    pub fn sends_files(&self) -> bool {
        matches!(self.file_transfer, FileTransferDirections::HostToClient | FileTransferDirections::Both)
    }
}

fn minutes(value: u32) -> Option<Duration> {
    (value > 0).then(|| Duration::from_secs(value as u64 * 60))
}
