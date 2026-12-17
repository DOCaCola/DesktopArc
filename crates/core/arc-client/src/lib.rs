// SPDX-License-Identifier: MPL-2.0

//! The client side of a DesktopArc session, design documents 04 and 05.
//!
//! The native clients call this crate through UniFFI. [`ClientSession::connect`]
//! starts a thread that opens the host's TLS WebSocket, runs the WebRTC
//! transport, and reports every step to the [`SessionDelegate`]. Video skips
//! UniFFI and reaches the client through the C callback that
//! [`video::arc_client_set_video_sink`] registers, declared in
//! `include/arc_client.h`.
//!
//! On first use the session reports the host's fingerprint with the sign-in
//! state. Signing in accepts the host, and the client stores the hex
//! fingerprint as the pin for later sessions.

mod account;
pub mod audio;
mod clipboard;
mod files;
mod gamepad;
mod input;
mod key;
#[cfg(target_os = "macos")]
mod logging;
mod nearby;
mod signaling;
pub mod video;
mod worker;

pub use account::{
    AccountDelegate, AccountHost, AccountInfo, AccountStatus, BrokerAccount, BrokerConnectionMode, BrokerEnrollment,
    BrokerSettings, EnrollmentCode, EnrollmentDelegate,
};
pub use clipboard::{ClipboardData, ClipboardOptions, ClipboardTransferUpdate};
pub use files::{FileOptions, FileTransferId, FileTransferUpdate, HostFileList, TransferDirection};
pub use nearby::{NearbyBrowser, NearbyDelegate, NearbyHostInfo};

use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};

use arc_identity::DeviceKey;
use arc_keymap::names;
use arc_keymap::profile as keymap;
use arc_keymap::send_keys;
use arc_proto::v1::{DisplayMode, DisplayRequest, VirtualDisplaySizing, VirtualDisplaySpec};
use crossbeam_channel::Sender;

use crate::clipboard::ClipboardRequest;
use crate::files::FilesRequest;
use crate::input::InputEvent;
use crate::worker::Request;

uniffi::setup_scaffolding!();

#[derive(Debug, thiserror::Error, uniffi::Error)]
pub enum ClientError {
    #[error("{message}")]
    DeviceKey { message: String },
    #[error("{message}")]
    Wake { message: String },
    #[error("{message}")]
    Broker { message: String },
}

/// Hex fingerprint of this device's key, which creates the key on first use.
/// Hosts list paired devices by it, so the client shows it in its settings.
#[uniffi::export]
pub fn device_fingerprint(key_path: String) -> Result<String, ClientError> {
    let key = key::load_or_create(Path::new(&key_path))
        .map_err(|error| ClientError::DeviceKey { message: format!("{error:#}") })?;
    Ok(key.fingerprint().to_hex())
}

/// The protocol major version of this client. A nearby host with a higher
/// `protocol_version` needs a newer client, design document 15.
#[uniffi::export]
pub fn protocol_major() -> u32 {
    arc_proto::PROTOCOL_MAJOR
}

/// Sends the core's log to the system log, on macOS with subsystem
/// `org.desktoparc.client` and category `core`, where info messages keep
/// the default level so the system stores them. The `DESKTOPARC_LOG`
/// environment variable sets the filter. By default it is info, with warnings
/// only from the TURN client, which logs each poll of an allocation at info.
/// The app reads a variable of its own because a `RUST_LOG` set for the
/// whole login session is meant for other tools. Call it once at launch.
#[uniffi::export]
pub fn start_logging() {
    use tracing_subscriber::EnvFilter;
    use tracing_subscriber::layer::SubscriberExt;
    use tracing_subscriber::util::SubscriberInitExt;

    let filter = EnvFilter::try_from_env("DESKTOPARC_LOG").unwrap_or_else(|_| arc_transport::DEFAULT_LOG_FILTER.into());
    let registry = tracing_subscriber::registry().with(filter);
    #[cfg(target_os = "macos")]
    registry.with(logging::SystemLog::new("org.desktoparc.client", "core")).init();
    #[cfg(not(target_os = "macos"))]
    registry.with(tracing_subscriber::fmt::layer()).init();
}

/// HID keyboard usage of a macOS virtual key code from `NSEvent.keyCode`.
/// `iso_keyboard` swaps the two keys that ISO Apple keyboards report swapped, design document 05.
#[uniffi::export]
pub fn mac_key_usage(key_code: u16, iso_keyboard: bool) -> Option<u16> {
    arc_keymap::macos::usage_for_key_code(key_code, iso_keyboard)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum HostPlatform {
    Mac,
    Windows,
}

impl From<HostPlatform> for keymap::Platform {
    fn from(platform: HostPlatform) -> keymap::Platform {
        match platform {
            HostPlatform::Mac => keymap::Platform::Mac,
            HostPlatform::Windows => keymap::Platform::Windows,
        }
    }
}

/// Which arrangement of the keys beside the space bar the host sees, design document 11.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum KeyLayout {
    /// Control, Option, Command from the outside in.
    Mac,
    /// Ctrl, Win, Alt from the outside in.
    Windows,
}

/// Sends the physical key `from` as the keys `to`, pressed in order. All are HID keyboard usages.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct KeyRemap {
    pub from: u16,
    pub to: Vec<u16>,
}

/// How the session turns the keys from `send_key` into host keys, design document 11.
/// Remaps apply first, then the layout, then the shortcut conversions.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct KeyboardProfile {
    pub layout: KeyLayout,
    /// Converts Mac shortcuts for a Windows host, for example Command+C to
    /// Ctrl+C. Applies while `layout` is the client's own layout.
    pub shortcut_conversions: bool,
    /// Option and Command, as the host keys the layout sends for them, reach
    /// the host only with the next key or click, or as a tap when released on
    /// their own, so Mac shortcuts that macOS handles leave nothing on the host.
    pub delays_modifiers: bool,
    pub remaps: Vec<KeyRemap>,
}

impl From<KeyboardProfile> for keymap::KeyboardProfile {
    fn from(profile: KeyboardProfile) -> keymap::KeyboardProfile {
        keymap::KeyboardProfile {
            remaps: profile
                .remaps
                .into_iter()
                .map(|remap| keymap::KeyRemap { from: remap.from, to: remap.to })
                .collect(),
            layout: profile.layout.into(),
            shortcut_conversions: profile.shortcut_conversions,
            delays_modifiers: profile.delays_modifiers,
        }
    }
}

impl From<KeyLayout> for keymap::KeyLayout {
    fn from(layout: KeyLayout) -> keymap::KeyLayout {
        match layout {
            KeyLayout::Mac => keymap::KeyLayout::Mac,
            KeyLayout::Windows => keymap::KeyLayout::Windows,
        }
    }
}

impl From<keymap::KeyLayout> for KeyLayout {
    fn from(layout: keymap::KeyLayout) -> KeyLayout {
        match layout {
            keymap::KeyLayout::Mac => KeyLayout::Mac,
            keymap::KeyLayout::Windows => KeyLayout::Windows,
        }
    }
}

/// The profile a session uses until the client sets one. It keeps the
/// client's own layout, converts shortcuts when the host runs the other
/// platform, and delays modifiers on Macs.
#[uniffi::export]
pub fn default_keyboard_profile(host: HostPlatform) -> KeyboardProfile {
    let profile = keymap::KeyboardProfile::default_for(worker::client_platform(), host.into());
    KeyboardProfile {
        layout: profile.layout.into(),
        shortcut_conversions: profile.shortcut_conversions,
        delays_modifiers: profile.delays_modifiers,
        remaps: Vec::new(),
    }
}

/// What an entry of the Send keys menu does.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum SendKeysAction {
    /// HID usages for `ClientSession::send_key_combination`.
    Keys { usages: Vec<u16> },
    /// Ctrl+Alt+Del, sent with `ClientSession::secure_attention`.
    SecureAttention,
}

#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct SendKeysEntry {
    pub title: String,
    pub action: SendKeysAction,
}

#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct SendKeysGroup {
    pub title: String,
    pub entries: Vec<SendKeysEntry>,
}

/// The Send keys menu for a host's platform, groups and entries in display
/// order with English titles, design document 11.
#[uniffi::export]
pub fn send_keys_menu(host: HostPlatform) -> Vec<SendKeysGroup> {
    send_keys::menu(host.into())
        .into_iter()
        .map(|group| SendKeysGroup {
            title: group.title,
            entries: group
                .entries
                .into_iter()
                .map(|entry| SendKeysEntry {
                    title: entry.title,
                    action: match entry.action {
                        send_keys::SendKeysAction::Keys(usages) => SendKeysAction::Keys { usages },
                        send_keys::SendKeysAction::SecureAttention => SendKeysAction::SecureAttention,
                    },
                })
                .collect(),
        })
        .collect()
}

/// Name of the key with this HID usage on the keyboards of a platform, for
/// example "Left Option" on a Mac and "Left Alt" on Windows. None for keys
/// that DesktopArc does not offer, design document 11.
#[uniffi::export]
pub fn key_name(usage: u16, platform: HostPlatform) -> Option<String> {
    names::key_name(usage, platform.into()).map(String::from)
}

/// HID usages the key remapping editor offers as targets, in usage order.
#[uniffi::export]
pub fn remap_target_keys() -> Vec<u16> {
    names::remap_target_keys()
}

#[derive(Clone, Debug, uniffi::Record)]
pub struct ClientConfig {
    /// Host name or IP address.
    pub host: String,
    /// Signaling port, 40400 by default.
    pub port: u16,
    /// File with this device's private key, created on first use.
    pub key_path: String,
    pub device_name: String,
    /// Hex fingerprint of the host key from an earlier session. A host with
    /// another key fails the TLS handshake.
    pub pinned_fingerprint: Option<String>,
    /// The video codec the session asks the host for. The session offers
    /// every codec of `decoders`, so a host that encodes none of this one
    /// or picks codecs itself streams another.
    pub codec: CodecPreference,
    /// The color format the session asks the host for first. The session
    /// also offers 4:2:0 8-bit, which every host encodes.
    pub color_format: ColorFormat,
    /// The codecs and color formats the client decodes. The session offers
    /// the host only these.
    pub decoders: Vec<DecoderFormat>,
    /// The speakers that play host sound. `arc_client_read_audio` fills
    /// frames with their channels, and the host sends at most as many.
    pub speakers: SpeakerLayout,
    /// Clipboard sharing from the start of the session. `ClientSession::set_clipboard_options` changes it.
    pub clipboard: ClipboardOptions,
    /// File transfer from the start of the session. `ClientSession::set_file_options` changes it.
    pub files: FileOptions,
    /// The session starts view-only. `ClientSession::set_observing` changes it.
    pub start_observing: bool,
    /// This device's screens, the first one being the screen the session
    /// window opens on. The host offers virtual display sizes that match them.
    pub screens: Vec<ClientScreenInfo>,
}

/// One finger on a touch screen, design document 17.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct TouchContact {
    /// 0 to 9. A finger keeps its id while it stays on the screen.
    pub id: u8,
    pub display: u32,
    /// 0 to 65535 across the display.
    pub x: u16,
    /// 0 to 65535 down the display.
    pub y: u16,
}

/// One sample of a pen in range of the tablet, design document 17.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct PenSample {
    pub display: u32,
    /// 0 to 65535 across the display.
    pub x: u16,
    /// 0 to 65535 down the display.
    pub y: u16,
    /// 0 to 1024, 0 while the pen hovers.
    pub pressure: u16,
    /// Degrees from -90 to 90, positive toward the right.
    pub tilt_x: i8,
    /// Degrees from -90 to 90, positive toward the user.
    pub tilt_y: i8,
    /// Clockwise degrees from 0 to 359.
    pub rotation: u16,
    /// The tip or the eraser touches the tablet.
    pub touching: bool,
    /// A barrel button is down.
    pub barrel: bool,
    /// The eraser end points at the tablet.
    pub inverted: bool,
}
/// The make of a game controller, design document 11.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum GamepadKind {
    Generic,
    Xbox,
    PlayStation,
    Nintendo,
}

/// A client controller for `ClientSession::gamepad_connected`.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct GamepadInfo {
    /// 0 to 3, unique among the connected controllers.
    pub index: u32,
    pub kind: GamepadKind,
    pub name: String,
    /// The controller has a gyroscope and an accelerometer.
    pub motion: bool,
    pub touchpad: bool,
    pub rumble: bool,
    /// Rumble motors in the triggers.
    pub trigger_rumble: bool,
    /// A light bar whose color the host can set.
    pub light: bool,
}

/// Motion axes point right, up, and toward the player for a controller
/// held level in front of the player.
#[derive(Clone, Copy, Debug, PartialEq, uniffi::Record)]
pub struct GamepadMotion {
    /// Radians per second, counterclockwise around each axis.
    pub gyro_x: f32,
    pub gyro_y: f32,
    pub gyro_z: f32,
    /// Meters per second squared, gravity included.
    pub accel_x: f32,
    pub accel_y: f32,
    pub accel_z: f32,
}

/// A finger on a controller's touchpad.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct GamepadTouch {
    /// 0 or 1.
    pub finger: u8,
    /// 0 to 65535 across the touchpad.
    pub x: u16,
    /// 0 to 65535 down the touchpad.
    pub y: u16,
}

/// The full state of a client controller.
#[derive(Clone, Debug, PartialEq, uniffi::Record)]
pub struct GamepadInput {
    pub index: u32,
    /// Bits in the order of design document 11 and `arc_proto::gamepad`,
    /// starting with the bottom face button.
    pub buttons: u32,
    /// Positive to the right and up.
    pub left_x: i16,
    pub left_y: i16,
    pub right_x: i16,
    pub right_y: i16,
    pub left_trigger: u16,
    pub right_trigger: u16,
    /// For controllers that connected with motion.
    pub motion: Option<GamepadMotion>,
    /// At most two fingers.
    pub touches: Vec<GamepadTouch>,
}

/// What a game on the host asks of a controller. All zero motors stop it.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct GamepadFeedback {
    pub index: u32,
    /// 0 to 65535 for the large motor in the left grip.
    pub low_frequency: u16,
    /// 0 to 65535 for the small motor in the right grip.
    pub high_frequency: u16,
    pub left_trigger: u16,
    pub right_trigger: u16,
    /// The light bar's color as 0xRRGGBB, None to leave it.
    pub light: Option<u32>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum SignInOption {
    /// User name and password of an account on the host.
    HostAccount,
    /// A device the host paired at an earlier sign-in.
    PairedDevice,
    /// The person signed in at the host allows the session in a dialog.
    AttendedApproval,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum AccessRole {
    Owner,
    Controller,
    Viewer,
}

#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct HostIdentity {
    pub name: String,
    pub platform: HostPlatform,
    /// Hex form, which the client stores as the pin.
    pub fingerprint: String,
    /// Ten groups of four hex digits, the form the host shows for comparison.
    pub fingerprint_display: String,
    /// The `id` key of the host's local network advertisement.
    pub short_id: String,
    /// No pin was configured, so the user compares the fingerprint before signing in.
    pub first_use: bool,
}

#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct HostMonitorInfo {
    pub index: u32,
    /// Name from the monitor's EDID, empty for monitors without one.
    pub name: String,
    pub width: u32,
    pub height: u32,
    pub refresh_mhz: u32,
    pub scale_percent: u32,
    pub x: i32,
    pub y: i32,
    pub primary: bool,
    pub is_virtual: bool,
}

/// A screen of the client device, design document 03.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct ClientScreenInfo {
    /// Size in pixels.
    pub width: u32,
    pub height: u32,
    /// Backing scale factor times 100, so 200 for a Retina screen.
    pub scale_percent: u32,
    /// Refresh rate in millihertz, 120000 for a 120 Hz screen.
    pub refresh_mhz: u32,
    /// Position in the client's screen layout, in pixels.
    pub x: i32,
    pub y: i32,
    /// Pixel size of a full-screen window, which leaves out the menu bar
    /// strip beside a notch. The same as the screen size without a notch.
    pub fullscreen_width: u32,
    pub fullscreen_height: u32,
    /// The brightest value the screen shows relative to SDR white, times
    /// 100, so 100 for an SDR screen.
    pub hdr_headroom_percent: u32,
}

/// What the host can do with virtual displays, in the signed-in state.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct VirtualDisplayOffer {
    /// How many virtual displays the host creates at once.
    pub max_displays: u32,
    /// The largest size in pixels the host creates. Larger requests shrink to it.
    pub max_width: u32,
    pub max_height: u32,
    /// The Windows scale factor the host suggests, 100 to 300.
    pub default_scale_percent: u32,
    /// The host keeps the virtual display after the session when
    /// `ClientSession::request_virtual_displays` asks for it.
    pub keeps_after_disconnect: bool,
}

/// Why a host offers no virtual displays, design document 03.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum VirtualDisplayAbsence {
    /// The virtual display driver is not installed on the host.
    NotInstalled,
    /// The host settings turn virtual displays off.
    TurnedOff,
    /// The host could not query its virtual display driver.
    DriverFailed,
}

/// A virtual display of a chosen size, design document 03.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct VirtualDisplaySize {
    /// Size in pixels. The host rounds odd values down to even ones.
    pub width: u32,
    pub height: u32,
    /// Refresh rate in millihertz, 0 for 60 Hz.
    pub refresh_mhz: u32,
    /// Windows scale factor, 100 to 300.
    pub scale_percent: u32,
}

/// A virtual display and its position on the host's desktop in pixels,
/// for `ClientSession::request_virtual_displays`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct PlacedVirtualDisplay {
    pub size: VirtualDisplaySize,
    pub x: i32,
    pub y: i32,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum VideoCodecKind {
    H264,
    Hevc,
    Av1,
}

/// Chroma subsampling and bit depth of the video, design document 02.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum ColorFormat {
    /// Color at half the resolution in both directions, 8 bits per sample.
    Yuv420Bit8,
    /// Color at full resolution, which keeps colored text and thin lines sharp.
    Yuv444Bit8,
    /// 10 bits per sample, which removes banding from gradients.
    Yuv420Bit10,
    Yuv444Bit10,
}

/// A codec and color format that the client decodes.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct DecoderFormat {
    pub codec: VideoCodecKind,
    pub format: ColorFormat,
}

/// The speakers that play host sound, design document 13. Frames from
/// `arc_client_read_audio` hold front left, front right, center, LFE, rear
/// left, rear right, side left, and side right, as far as the layout has them.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum SpeakerLayout {
    Stereo,
    /// Six channels, front left to rear right.
    Surround51,
    /// Eight channels, the six of 5.1 and the side pair.
    Surround71,
}

#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct StreamedDisplayInfo {
    /// Display index for input, cursor updates, and the video sink.
    pub display: u32,
    /// The index of the host monitor the display shows, in the monitors of
    /// the Streaming state.
    pub monitor_index: u32,
    pub codec: VideoCodecKind,
    pub width: u32,
    pub height: u32,
    pub refresh_mhz: u32,
    pub is_virtual: bool,
    /// Host encoder name for the statistics overlay.
    pub encoder: String,
    /// Chroma subsampling and bit depth of the stream.
    pub color_format: ColorFormat,
    /// The stream carries HDR video with the PQ transfer function and BT.2020 primaries.
    pub hdr: bool,
    /// An app on the host, such as a game, set the display's mode. The host
    /// keeps that mode through window resizes until the app gives it back.
    pub resolution_set_by_app: bool,
    /// The app that set the mode, empty when the host cannot tell.
    pub resolution_app_name: String,
}

/// Why the host refused a sign-in, design document 06. Locked, disabled,
/// and unknown accounts count as wrong credentials, so clients learn nothing
/// about the host's accounts.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum SignInFailure {
    /// A reason this client does not know. The message describes it.
    Unspecified,
    WrongCredentials,
    /// The password is right, but it expired or has to be changed at the host first.
    PasswordChangeRequired,
    /// Accounts without a password cannot sign in from another device.
    EmptyPassword,
    /// Repeated failures locked the method until `retry_after_seconds` pass.
    TooManyAttempts,
    /// The host turned this sign-in method off.
    MethodDisabled,
    /// The host has no pairing for this device, or the device proof failed.
    NotPaired,
    ResumeExpired,
    /// The host could not check the sign-in.
    HostError,
    /// Someone uses the host computer's own keyboard or mouse, and the host
    /// refuses new sessions meanwhile.
    ComputerInUse,
    /// The person at the host declined the request.
    Declined,
    /// No one is signed in at the host to ask, or the host's screen is locked.
    NoOnePresent,
    /// The person at the host did not answer the request within 60 seconds.
    NotAnswered,
    /// The person at the host is answering another request. Asking again
    /// shortly can succeed.
    Busy,
}

#[derive(Clone, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum SessionState {
    Connecting,
    /// The host waits for a sign-in. Calling a sign-in method accepts the host.
    AwaitingSignIn {
        host: HostIdentity,
        options: Vec<SignInOption>,
    },
    /// The sign-in was refused. Another attempt is possible after `retry_after_seconds`.
    SignInFailed {
        failure: SignInFailure,
        message: String,
        retry_after_seconds: u32,
    },
    /// The host shows the request of `ClientSession::sign_in_attended` to the
    /// person signed in there, and the session waits for their answer.
    AwaitingApproval,
    /// Signed in. The client requests a display next.
    SignedIn {
        account: String,
        role: AccessRole,
        monitors: Vec<HostMonitorInfo>,
        /// The host's adapter addresses for Wake-on-LAN, as six
        /// colon-separated hex bytes. Clients save them with the computer.
        mac_addresses: Vec<String>,
        /// None when the host has no virtual display driver or has it turned off.
        virtual_display: Option<VirtualDisplayOffer>,
        /// Why `virtual_display` is None, when the host says.
        virtual_display_absence: Option<VirtualDisplayAbsence>,
        /// The host injects pen input from `ClientSession::send_pen`. Clients
        /// send pens to other hosts as a mouse.
        pen_input: bool,
        /// The host injects touch from `ClientSession::send_touch`.
        touch_input: bool,
        /// The host creates virtual game controllers for the controllers of
        /// `ClientSession::gamepad_connected` while the session owns input.
        gamepad_input: bool,
        /// The host picks the codec itself and ignores `ClientConfig::codec`.
        host_chooses_codec: bool,
        /// The host signs in accounts at its sign-in or lock screen through
        /// `ClientSession::console_sign_in` while the session owns input.
        console_sign_in: bool,
    },
    /// Video runs for these displays. Sent again when a display changes, for
    /// example when the host switched encoders.
    Streaming {
        displays: Vec<StreamedDisplayInfo>,
        /// The host's monitors as they are now. They change when the host
        /// restores its monitors after virtual displays, or when a monitor
        /// is plugged in or removed.
        monitors: Vec<HostMonitorInfo>,
        /// The host streams virtual displays. False after the host moved the
        /// session to its own monitors, for example after the local restore
        /// shortcut or when another program removed the virtual displays.
        virtual_displays: bool,
        /// Message for the user, for example after the host switched back to its own displays.
        notice: String,
    },
    /// The connection dropped and the session reconnects without a new
    /// sign-in. Streaming follows once it is back, Closed when the host's
    /// 60 second resume window ends first.
    Reconnecting {
        attempt: u32,
        reason: String,
    },
    /// The session ended. `reason` describes the end for logs and details.
    Closed {
        end: SessionEnd,
        reason: String,
    },
}

/// Why the host is about to end the session, design document 06.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum SessionEndWarningReason {
    /// The session sent no input for the host's idle timeout.
    IdleTimeout,
    /// The session reaches the host's time limit.
    TimeLimit,
}

/// Why a session ended, so the app can say what to do next.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum SessionEnd {
    /// This client disconnected or released the session.
    Disconnected,
    /// The host ended the session.
    EndedByHost,
    /// The host serves another device.
    HostBusy,
    /// A new connection from this device took the session over.
    Replaced,
    /// The host shut down.
    HostShutdown,
    /// The host did not answer on its address and port.
    HostUnreachable,
    /// The host presented a key that differs from the pinned one. The app
    /// warns the user, who can pin the new key after comparing fingerprints
    /// with the host.
    HostKeyChanged {
        pinned_fingerprint: String,
        pinned_fingerprint_display: String,
        presented_fingerprint: String,
        presented_fingerprint_display: String,
    },
    /// The connection broke and did not come back within the resume window.
    ConnectionLost,
    /// This client's protocol version is older than the host's.
    ClientOutdated,
    /// The host's protocol version is older than this client's.
    HostOutdated,
    /// The host restarted while the session waited to resume, so a new sign-in is needed.
    HostRestarted,
    /// This device removed its own pairing with `ClientSession::remove_my_access`.
    AccessRemoved,
    /// The session sent no input for the host's idle timeout.
    IdleTimeout,
    /// The session reached the host's time limit.
    TimeLimit,
    /// Another failure, which the reason describes.
    Failed,
}

/// A cursor shape. The host sends its pixels once, and later only its hash.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct CursorImage {
    /// Stable for the same pixels, size, and hotspot, so clients can cache the shape by it.
    pub hash: u64,
    pub width: u32,
    pub height: u32,
    pub hotspot_x: i32,
    pub hotspot_y: i32,
    /// Width times height pixels, 4 bytes each, in A, R, G, B order with premultiplied alpha.
    pub argb: Vec<u8>,
    /// One bit per pixel, most significant bit first, rows padded to whole
    /// bytes. Set bits invert the screen. Empty when nothing inverts.
    pub inversion_mask: Vec<u8>,
    /// Scale the host drew the shape for, times 100.
    pub scale_percent: u32,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct CursorPlacement {
    pub display: u32,
    /// 0 to 65535 across the display.
    pub x: u32,
    /// 0 to 65535 down the display.
    pub y: u32,
    pub visible: bool,
}

/// One client of a shared session, design document 18.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct SessionParticipant {
    pub id: u32,
    /// The account's display name, or the requester's name for Ask to Share Screen.
    pub name: String,
    pub device_name: String,
    pub role: AccessRole,
    pub owns_input: bool,
    /// The entry of this client.
    pub is_you: bool,
}

/// The pointer of another client of a shared session over the video.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct ParticipantPlacement {
    pub participant: u32,
    pub display: u32,
    /// 0 to 65535 across the display.
    pub x: u32,
    /// 0 to 65535 down the display.
    pub y: u32,
    pub visible: bool,
}

/// Lock key states of the host, for the Send keys menu, design document 11.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct LockKeyState {
    pub caps_lock: bool,
    pub num_lock: bool,
    pub scroll_lock: bool,
}

/// The video codec a session asks the host for, design document 05.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum CodecPreference {
    /// AV1 where the client decodes it in hardware and the host encodes it,
    /// else HEVC where the host encodes it, else H.264.
    Automatic,
    H264,
    Hevc,
    Av1,
}

/// What the host sees of the app in front, for automatic mouse capture in
/// game mode, design document 11.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct CaptureHint {
    /// The host recommends capturing the mouse.
    pub capture: bool,
    /// The app confines the cursor to a rectangle.
    pub cursor_confined: bool,
    /// The app hides the cursor.
    pub cursor_hidden: bool,
    /// The app's window covers a whole display.
    pub fullscreen_window: bool,
}

/// A sound output device on the host, design document 13.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct HostAudioEndpoint {
    /// The identifier to put into `AudioSettings.endpoint_id`.
    pub id: String,
    /// The name Windows shows for the device.
    pub name: String,
    /// The device is the host's default output.
    pub is_default: bool,
}

/// The virtual audio cable that carries the microphone to apps on the host, design document 13.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct HostMicrophoneCable {
    /// The side the host plays the microphone into.
    pub render_name: String,
    /// The side apps on the host record from, which users pick as their microphone there.
    /// Empty for a cable that the host settings name by its render side alone.
    pub capture_name: String,
}

/// How the host sets the video bitrate, design document 13.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum Bandwidth {
    /// The encoders follow the bandwidth estimate, between 1 and 50 Mbps.
    Automatic,
    /// As automatic, never above the limit.
    AutomaticWithLimit { kbps: u32 },
    /// The encoders hold this rate, from 1 to 150 Mbps.
    Fixed { kbps: u32 },
}

/// What the encoder gives up first when bandwidth runs short.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum QualityPreference {
    Balanced,
    /// Keeps the frame rate, for games.
    Smoothness,
    /// Keeps image quality, for text and design work.
    Sharpness,
}

/// The video part of the stream settings, which apply per computer.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Record)]
pub struct VideoSettings {
    pub bandwidth: Bandwidth,
    pub quality: QualityPreference,
    /// Frames per second at most, 0 for no limit. The setting Match display
    /// passes the refresh rate of the client's screen.
    pub frame_rate_limit: u32,
}

/// Host sound settings, design document 13.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct AudioSettings {
    pub enabled: bool,
    /// 256 kbps in place of 128 kbps.
    pub high_quality: bool,
    /// The host output device to capture, by its ID from
    /// `on_host_audio_endpoints`. None follows the host's default device.
    pub endpoint_id: Option<String>,
    /// Holds host sound back by 0 to 500 ms, for a picture that trails the sound.
    pub sync_delay_ms: u32,
    /// Keeps the client's sound buffer between 10 and 40 ms in place of 20
    /// to 80 ms, for networks with little jitter.
    pub low_latency: bool,
}

/// One display's stream over the last second, for the statistics overlay.
#[derive(Clone, Debug, PartialEq, uniffi::Record)]
pub struct StreamStatistics {
    pub display: u32,
    pub encoder: String,
    /// The rate the host's encoder aims for.
    pub target_kbps: u32,
    /// The host's bandwidth estimate for the whole session.
    pub estimate_kbps: u32,
    /// The rate the host sent.
    pub sent_kbps: u32,
    /// Frames the host encoded.
    pub encoded_frames: u32,
    pub encode_p50_us: u32,
    pub encode_p95_us: u32,
    /// Frame rate that reached this client since the previous report.
    pub received_fps: f32,
    /// Bitrate that reached this client since the previous report.
    pub received_kbps: u32,
    /// Keyframes this client asked for since the previous report, after lost
    /// frames, on a new track, or after `request_keyframe`.
    pub keyframe_requests: u32,
    /// Median time in microseconds from capture on the host to arrival at
    /// this client since the previous report, through the clock sync with
    /// the host. It covers encoding, pacing, and the network. 0 before the
    /// clock sync has a measurement or without frames.
    pub arrival_p50_us: u32,
    /// Longest of those times.
    pub arrival_max_us: u32,
    /// Round trip between host and client in microseconds, as the host measured it, 0 before the first measurement.
    pub round_trip_us: u32,
    /// Share of the host's packets that the client reported lost in the last second.
    pub loss_fraction: f32,
    /// The addresses the media flows between, once the connection chose them.
    pub route: Option<MediaRoute>,
}

/// The pair of addresses the connection uses, as this client sees it.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct MediaRoute {
    /// This client's address and port.
    pub local_address: String,
    /// The host's address and port.
    pub remote_address: String,
    /// "udp", "tcp", "ssltcp", or "tls".
    pub protocol: String,
    /// The TURN server that relays this client's media, when it does.
    pub relay: Option<MediaRelay>,
}

/// The TURN server leg of a relayed connection.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct MediaRelay {
    /// The server's URL as configured.
    pub server: String,
    /// "udp", "tcp", or "tls" between this client and the server.
    pub protocol: String,
}

/// Receives the session's progress on the session's thread.
#[uniffi::export(with_foreign)]
pub trait SessionDelegate: Send + Sync {
    fn on_state(&self, state: SessionState);
    fn on_cursor_image(&self, image: CursorImage);
    /// The host switched to a shape the client received before.
    fn on_cursor_cached(&self, hash: u64);
    fn on_cursor_position(&self, position: CursorPlacement);
    /// The host's lock keys, sent after sign-in and whenever one changes.
    fn on_lock_keys(&self, state: LockKeyState);
    /// The host reported an error that leaves the session running.
    fn on_error(&self, message: String);
    /// Arrives once a second for each streamed display.
    fn on_statistics(&self, statistics: StreamStatistics);
    /// The host's clipboard changed. The client places these formats as
    /// delayed formats. Their data arrives with `on_clipboard_data`, and a
    /// paste that comes first calls `ClientSession::clipboard_format_needed` and waits.
    fn on_clipboard_offer(&self, sequence: u64, mimes: Vec<String>, sensitive: bool);
    /// A format of the host's offer arrived in full.
    fn on_clipboard_data(&self, sequence: u64, mime: String, data: Vec<u8>);
    /// The rest of the host's offer will not arrive, so waiting pastes end empty.
    fn on_clipboard_cancelled(&self, sequence: u64);
    /// The host's offer holds files, design document 16. The list arrives
    /// instead of `on_clipboard_data` for its format, and a paste on the
    /// client fetches the files with `ClientSession::request_host_files`.
    fn on_clipboard_files(&self, sequence: u64, files: HostFileList);
    /// The host pastes formats of the client's last types-only offer. The
    /// client reads them and answers with `ClientSession::provide_clipboard`.
    fn on_clipboard_read(&self, sequence: u64, mimes: Vec<String>);
    /// A clipboard transfer progressed or ended, for a progress display. The
    /// sequence is the sender's offer. Data to the host counts once the host
    /// acknowledged it, and data from the host once it arrived.
    fn on_clipboard_transfer(&self, direction: TransferDirection, sequence: u64, update: ClipboardTransferUpdate);
    /// Whether this client owns the host's keyboard, mouse, and clipboard,
    /// sent after sign-in and after every change. Input from a client that
    /// observes stays on the client.
    fn on_input_ownership(&self, owns_input: bool);
    /// Nothing arrived from the host for two seconds, or something arrives
    /// again. After six seconds of silence the session reconnects, and the
    /// Reconnecting state follows without a call with false.
    fn on_connection_interrupted(&self, interrupted: bool);
    /// The host's signs that the app in front wants relative mouse input,
    /// sent when they change. Game mode captures the mouse while `capture` is set.
    fn on_capture_hint(&self, hint: CaptureHint);
    /// The host's output devices, sent after sign-in and whenever one is
    /// added, removed, renamed, or becomes the default. A chosen device that
    /// is missing from the list plays no sound until it returns.
    /// `microphone_cable` is the cable for the microphone, None when the host has none.
    fn on_host_audio_endpoints(&self, endpoints: Vec<HostAudioEndpoint>, microphone_cable: Option<HostMicrophoneCable>);
    /// The end of one host log file, after `ClientSession::request_host_log`.
    /// `size` is the whole file's size in bytes, `text` at most its last 64 KiB.
    fn on_host_log(&self, name: String, size: u64, text: String);
    /// The session started or stopped taking the microphone through
    /// `arc_client_write_microphone`, after `ClientSession::set_microphone`
    /// or a change of input ownership. Clients record only while it runs. A
    /// host without a microphone cable refuses the microphone with
    /// `on_microphone_unavailable`, and the session turns it off.
    fn on_microphone_sending(&self, sending: bool);
    /// The host has no cable to play the microphone into, so the session
    /// turned the microphone off. The message says so for the user.
    fn on_microphone_unavailable(&self, message: String);
    /// A file transfer in either direction started, progressed, or ended,
    /// design document 16. Every transfer ends with one of Finished,
    /// Cancelled, or Failed, at the latest when the session closes.
    fn on_file_transfer(&self, transfer: FileTransferId, update: FileTransferUpdate);
    /// A request of `ClientSession::request_host_files` brings no transfer,
    /// because the host's files left its clipboard, the settings or input
    /// ownership do not allow files from the host, or the connection was lost.
    fn on_host_files_unavailable(&self, request: u64, message: String);
    /// The host ends the session in `seconds_left` seconds, sent about a
    /// minute ahead. Input withdraws an idle timeout, which arrives again
    /// with `withdrawn` set so the app hides the warning.
    fn on_session_end_warning(&self, reason: SessionEndWarningReason, seconds_left: u32, withdrawn: bool);
    /// The host created a virtual controller for the client's controller
    /// at `index`, emulating `emulated`, or could not, which `message` explains.
    /// The host answers again each time input returns to the session, and
    /// only an answer that differs from the last for the controller arrives here.
    fn on_gamepad_status(&self, index: u32, attached: bool, emulated: GamepadKind, message: String);
    /// The host's answer to `ClientSession::console_sign_in`. `message`
    /// says why the account was not signed in.
    fn on_console_sign_in_result(&self, signed_in: bool, message: String);
    /// A game on the host set the rumble or the light of a controller. The
    /// session sends all-zero motors when the host's feedback stops for 250
    /// ms, when the controller disconnects, and when the session loses input.
    fn on_gamepad_feedback(&self, feedback: GamepadFeedback);
    /// The clients of a shared session, design document 18, sent when
    /// someone joins, leaves, or takes control. A session with this client
    /// alone lists one participant or none.
    fn on_participants(&self, participants: Vec<SessionParticipant>);
    /// Another client's pointer moved over the video or left it. The pointer
    /// of a participant that owns input or left the session is no longer shown.
    fn on_participant_pointer(&self, pointer: ParticipantPlacement);
}

static NEXT_SESSION_ID: AtomicU64 = AtomicU64::new(1);

/// One connection to a host. Releasing the object ends the session.
#[derive(uniffi::Object)]
pub struct ClientSession {
    id: u64,
    requests: Sender<Request>,
    next_file_request: AtomicU64,
}

#[uniffi::export]
impl ClientSession {
    /// Starts connecting and returns at once. Progress arrives at the delegate.
    #[uniffi::constructor]
    pub fn connect(config: ClientConfig, delegate: Arc<dyn SessionDelegate>) -> Arc<ClientSession> {
        let id = NEXT_SESSION_ID.fetch_add(1, Ordering::Relaxed);
        let (requests, receiver) = crossbeam_channel::unbounded();
        worker::spawn(id, config, worker::SessionPath::Direct, delegate, receiver);
        Arc::new(ClientSession { id, requests, next_file_request: AtomicU64::new(1) })
    }

    /// Starts a session with a host of the account through the broker, design
    /// document 19. `config.host` and `config.port` stay unused.
    #[uniffi::constructor]
    pub fn connect_brokered(
        config: ClientConfig,
        account: Arc<BrokerAccount>,
        host_device_id: String,
        delegate: Arc<dyn SessionDelegate>,
    ) -> Arc<ClientSession> {
        let id = NEXT_SESSION_ID.fetch_add(1, Ordering::Relaxed);
        let (requests, receiver) = crossbeam_channel::unbounded();
        let path = worker::SessionPath::Broker { account: account.shared.clone(), host: host_device_id };
        worker::spawn(id, config, path, delegate, receiver);
        Arc::new(ClientSession { id, requests, next_file_request: AtomicU64::new(1) })
    }

    /// Identifies the session to `arc_client_set_video_sink`.
    pub fn id(&self) -> u64 {
        self.id
    }

    /// Signs in with an account on the host. `pair_device` asks the host to
    /// remember this device, so later sessions can sign in without a password.
    pub fn sign_in(&self, user_name: String, password: String, pair_device: bool) {
        self.request(Request::SignInHostAccount { user_name, password, pair_device });
    }

    /// Signs in as a device the host paired before.
    pub fn sign_in_paired_device(&self) {
        self.request(Request::SignInPairedDevice);
    }

    /// Asks the person signed in at the host to allow the session, design
    /// document 06. `requester_name` is the asking person's name, and
    /// `control` asks to control the host rather than watch it. The state
    /// turns to AwaitingApproval, and the person may allow less than asked,
    /// which the role in SignedIn shows.
    pub fn sign_in_attended(&self, requester_name: String, control: bool) {
        self.request(Request::SignInAttended { requester_name, control });
    }

    /// Streams host monitors by their indexes in the signed-in state, each
    /// on its own track, up to four. The position in the list becomes the
    /// display number in `StreamedDisplayInfo`, input, and cursor updates.
    /// An empty list streams the host's primary monitor.
    pub fn request_host_displays(&self, monitor_indexes: Vec<u32>) {
        self.request(Request::Display(DisplayRequest {
            mode: DisplayMode::HostDisplays as i32,
            host_monitor_indexes: monitor_indexes,
            ..Default::default()
        }));
    }

    /// Streams up to `VirtualDisplayOffer.max_displays` virtual displays
    /// at these positions while the host's physical monitors are off, in
    /// the signed-in state or during a session. The first display becomes
    /// the host's primary display, and the display numbers follow the order
    /// of the list. The host turns its monitors back on when the session
    /// ends or when the client requests host displays, and
    /// `keep_after_disconnect` asks hosts that keep virtual displays to
    /// leave them running after the session ends. With
    /// `fit_running_modes`, a host that already runs one virtual display
    /// shows it at the largest size of its running modes that fits in the
    /// requested size, without restarting the display driver, which would
    /// turn its monitors on for a moment. Clients set it for sizes that
    /// follow a window, and the Streaming state reports the size the host chose.
    /// `anticipated_sizes` are sizes the client may ask for later with
    /// `fit_running_modes`, such as a full-screen window, which the host
    /// keeps among its running modes.
    pub fn request_virtual_displays(
        &self,
        displays: Vec<PlacedVirtualDisplay>,
        anticipated_sizes: Vec<VirtualDisplaySize>,
        keep_after_disconnect: bool,
        fit_running_modes: bool,
    ) {
        self.request(Request::Display(DisplayRequest {
            mode: DisplayMode::VirtualDisplaysOnly as i32,
            sizing: VirtualDisplaySizing::Fixed as i32,
            virtual_displays: displays
                .into_iter()
                .map(|display| VirtualDisplaySpec {
                    width_px: display.size.width,
                    height_px: display.size.height,
                    refresh_mhz: display.size.refresh_mhz,
                    scale_percent: display.size.scale_percent,
                    x: display.x,
                    y: display.y,
                })
                .collect(),
            keep_after_disconnect,
            fit_running_modes,
            anticipated_sizes: anticipated_sizes
                .into_iter()
                .map(|size| VirtualDisplaySpec {
                    width_px: size.width,
                    height_px: size.height,
                    refresh_mhz: size.refresh_mhz,
                    scale_percent: size.scale_percent,
                    ..Default::default()
                })
                .collect(),
            ..Default::default()
        }));
    }

    /// A key of the HID keyboard page (0x07) went down or up. The session's
    /// keyboard profile decides which keys the host receives.
    pub fn send_key(&self, usage: u16, down: bool) {
        self.request(Request::Input(InputEvent::Key { usage, down }));
    }

    /// Replaces the keyboard profile. Keys held down at the time come up as
    /// the host keys they went down as.
    pub fn set_keyboard_profile(&self, profile: KeyboardProfile) {
        self.request(Request::KeyboardProfile(profile.into()));
    }

    /// Presses HID usages in order and releases them in reverse, past the
    /// keyboard profile, for the Send keys menu and the user's own entries.
    /// Modifiers the user holds come up for the combination and go down again after it.
    pub fn send_key_combination(&self, usages: Vec<u16>) {
        self.request(Request::KeyCombination(usages));
    }

    /// Moves the host pointer to a position from 0 to 65535 across and down the display.
    /// While another client of a shared session owns input, the position
    /// goes to the other clients as this client's pointer instead.
    pub fn send_pointer(&self, display: u32, x: u16, y: u16) {
        self.request(Request::Input(InputEvent::Pointer { display, x, y }));
    }

    /// The pointer left the video of the display, which hides it for the
    /// other clients of a shared session while this client does not own input.
    pub fn pointer_left(&self, display: u32) {
        self.request(Request::PointerLeft(display));
    }

    /// Moves the host pointer by unaccelerated mouse counts while the client
    /// captures the mouse in game mode, design document 11. The host applies
    /// its own pointer speed. The first call after `send_pointer` starts a
    /// new capture, and buttons leave the host cursor in place until the
    /// next `send_pointer`.
    pub fn send_relative_motion(&self, display: u32, dx: i32, dy: i32) {
        self.request(Request::Input(InputEvent::RelativeMove { display, dx, dy }));
    }

    /// Types text on the host as Unicode characters, past the keyboard
    /// profile and the host's keyboard layout. Many games ignore this kind
    /// of input, design document 11.
    pub fn send_text(&self, text: String) {
        for character in text.chars() {
            self.request(Request::Input(InputEvent::Text { scalar: character.into() }));
        }
    }

    /// Presses or releases a mouse button at a position on the display.
    /// Buttons are 1 left, 2 right, 3 middle, 4 back, and 5 forward.
    pub fn send_button(&self, display: u32, button: u16, down: bool, x: u16, y: u16) {
        self.request(Request::Input(InputEvent::Button { display, button, down, x, y }));
    }

    /// A pen moved, pressed, or changed its buttons while in range of the
    /// tablet, design document 17. Only for hosts whose signed-in state
    /// sets `pen_input`.
    pub fn send_pen(&self, sample: PenSample) {
        self.request(Request::Input(InputEvent::Pen(sample)));
    }

    /// The pen left the range of the tablet.
    pub fn send_pen_leave(&self, display: u32) {
        self.request(Request::Input(InputEvent::PenLeave { display }));
    }

    /// Every finger on a touch screen, design document 17. A finger keeps
    /// its id while it stays on the screen, and an empty list lifts every
    /// finger. Send a frame when a finger lands, moves, or lifts, at most
    /// one per video frame. The host repeats fingers that stay still. Only
    /// for hosts whose signed-in state sets `touch_input`.
    pub fn send_touch(&self, contacts: Vec<TouchContact>) {
        self.request(Request::Input(InputEvent::Touch(contacts)));
    }

    /// A game controller connected, design document 11. The session passes
    /// it to hosts whose signed-in state sets `gamepad_input` while it owns
    /// input, also after reconnecting. Calling it again with the same index
    /// replaces the controller.
    pub fn gamepad_connected(&self, info: GamepadInfo) {
        self.request(Request::GamepadConnected(info));
    }

    pub fn gamepad_disconnected(&self, index: u32) {
        self.request(Request::GamepadDisconnected(index));
    }

    /// A connected controller's state changed. The session repeats the
    /// latest state every 100 ms.
    pub fn send_gamepad(&self, input: GamepadInput) {
        self.request(Request::Gamepad(input));
    }

    /// Scrolls by `delta` in units of 1/120 notch. Axis 0 is vertical with
    /// positive values away from the user, axis 1 is horizontal with positive values to the right.
    pub fn send_wheel(&self, display: u32, axis: u16, delta: i32) {
        self.request(Request::Input(InputEvent::Wheel { display, axis, delta }));
    }

    /// Releases every key and button the host holds for this client, for
    /// example when the session window loses focus.
    pub fn release_all(&self) {
        self.request(Request::Input(InputEvent::ReleaseAll));
    }

    /// Sends Ctrl+Alt+Del.
    pub fn secure_attention(&self) {
        self.request(Request::SecureAttention);
    }

    /// Asks the host to sign in this account at its sign-in screen, or to
    /// unlock it at its lock screen, for hosts whose signed-in state sets
    /// `console_sign_in`, while the session owns input. The answer arrives
    /// through `on_console_sign_in_result`.
    pub fn console_sign_in(&self, user_name: String, password: String) {
        self.request(Request::ConsoleSignIn { user_name, password });
    }

    /// Sets the host's Caps Lock to the client's state. Clients call it when
    /// the session window gains focus, design document 11.
    pub fn send_focus_caps_lock(&self, caps_lock: bool) {
        self.request(Request::FocusCapsLock(caps_lock));
    }

    /// Asks for a keyframe after the decoder failed. Frames of the display
    /// stop reaching the video sink until the keyframe arrives.
    pub fn request_keyframe(&self, display: u32) {
        self.request(Request::Keyframe(display));
    }

    /// Sets bandwidth, quality preference, and frame rate limit. The session
    /// sends them after sign-in and after every reconnect, and at once
    /// during the session, design document 13.
    pub fn set_video_settings(&self, settings: VideoSettings) {
        self.request(Request::VideoSettings(settings));
    }

    /// Turns host sound on or off. The client plays it by pulling samples
    /// through `arc_client_read_audio`, declared in `include/arc_client.h`.
    pub fn set_audio_settings(&self, settings: AudioSettings) {
        self.request(Request::AudioSettings(settings));
    }

    /// Changes clipboard sharing for the rest of the session.
    pub fn set_clipboard_options(&self, options: ClipboardOptions) {
        self.request(Request::ClipboardOptions(options));
    }

    /// The client's clipboard changed, read in full. Text is UTF-8
    /// `text/plain`. The client skips changes it made itself when it placed
    /// the host's formats, so they never echo back. `files` are the paths of
    /// copied files and folders, which the host's apps paste while the
    /// settings let files go to the host.
    pub fn clipboard_changed(&self, formats: Vec<ClipboardData>, files: Vec<String>, sensitive: bool) {
        self.clipboard(ClipboardRequest::Changed { formats, sensitive }, files);
    }

    /// The client's clipboard changed, and the client may read it only when
    /// the host pastes, as on a Mac whose pasteboard access asks the user.
    /// The host's paste arrives as `on_clipboard_read`. Copied files are the
    /// MIME type `application/x-desktoparc-file-list`.
    pub fn clipboard_types_changed(&self, mimes: Vec<String>, sensitive: bool) {
        self.clipboard(ClipboardRequest::TypesChanged { mimes, sensitive }, Vec::new());
    }

    /// Answers `on_clipboard_read`, with the paths of copied files when the
    /// host asked for them. No formats tell the host that the content is gone.
    pub fn provide_clipboard(&self, sequence: u64, formats: Vec<ClipboardData>, files: Vec<String>) {
        self.clipboard(ClipboardRequest::Read { sequence, formats }, files);
    }

    /// Sends the client's clipboard once, also when sending is off.
    pub fn send_clipboard(&self, formats: Vec<ClipboardData>, files: Vec<String>, sensitive: bool) {
        self.clipboard(ClipboardRequest::Send { formats, sensitive }, files);
    }

    /// Takes the host's latest clipboard once while receiving is off. It
    /// arrives as `on_clipboard_offer` when the host offered anything.
    pub fn get_host_clipboard(&self) {
        self.clipboard(ClipboardRequest::GetHost, Vec::new());
    }

    /// A paste on the client needs a format of the host's offer before its data arrived.
    pub fn clipboard_format_needed(&self, sequence: u64, mime: String) {
        self.clipboard(ClipboardRequest::FormatNeeded { sequence, mime }, Vec::new());
    }

    /// Pauses a display's video while its window is minimized or covered,
    /// and resumes it with a keyframe. The session repeats the pauses after
    /// a reconnect, design document 13.
    pub fn set_video_paused(&self, display: u32, paused: bool) {
        self.request(Request::VideoPause { display, paused });
    }

    /// Switches between controlling the host and watching it. A client
    /// that observes sends no input and gets no clipboard, design document
    /// 02. `on_input_ownership` reports the host's answer.
    pub fn set_observing(&self, observing: bool) {
        self.request(Request::Observe(observing));
    }

    /// Turns the client's microphone on or off for the rest of the session,
    /// design document 13. The session sends it while this client owns
    /// input, and `on_microphone_sending` tells the client when to record.
    pub fn set_microphone(&self, on: bool) {
        self.request(Request::Microphone(on));
    }

    /// Sends files and folders to the host, which puts them in its user's
    /// Downloads folder. Transfers run one after the other while this
    /// client owns input. Folders bring their contents, and symbolic links
    /// stay behind. Each transfer reports through `on_file_transfer`, and
    /// paths that cannot be sent through `on_error`.
    pub fn send_files(&self, paths: Vec<String>) {
        self.request(Request::Files(FilesRequest::Send(paths.into_iter().map(PathBuf::from).collect())));
    }

    /// Cancels a transfer in either direction. A transfer from the host
    /// deletes the file that was still arriving, and finished files stay.
    pub fn cancel_file_transfer(&self, transfer: FileTransferId) {
        self.request(Request::Files(FilesRequest::Cancel(transfer)));
    }

    /// Changes the transfer directions and the receive folder for the
    /// transfers that start from now on.
    pub fn set_file_options(&self, options: FileOptions) {
        self.request(Request::Files(FilesRequest::Options(options)));
    }

    /// Fetches entries of the host's file list, by their index from 0, into
    /// the folder, and returns the number of the request. The transfer
    /// reports through `on_file_transfer` with this number in Started, and
    /// keeps the entries' paths in the folder, where its files replace files
    /// of the same name. A request that brings no transfer ends with
    /// `on_host_files_unavailable`.
    pub fn request_host_files(&self, list: u64, entries: Vec<u32>, folder: String) -> u64 {
        let request = self.next_file_request.fetch_add(1, Ordering::Relaxed);
        let folder = PathBuf::from(folder);
        self.request(Request::Files(FilesRequest::Fetch { request, list, entries, folder }));
        request
    }

    /// Deletes this device's pairing on the host. The host ends the session
    /// with `SessionEnd::AccessRemoved`, and the next connection needs a
    /// host account. Works only while connected.
    pub fn remove_my_access(&self) {
        self.request(Request::RemoveAccess);
    }

    /// Asks the host for the end of its host and agent logs, for a problem
    /// report. Only owners may read them. Each file arrives with
    /// `on_host_log`, a refusal with `on_error`. Works only while connected.
    pub fn request_host_log(&self) {
        self.request(Request::HostLog);
    }

    pub fn disconnect(&self) {
        self.request(Request::Disconnect);
    }

    /// Drops the connection without telling the host, as a network failure
    /// would, so clients can test reconnecting.
    pub fn drop_connection(&self) {
        self.request(Request::DropConnection);
    }
}

impl ClientSession {
    /// A session that already closed ignores requests.
    fn request(&self, request: Request) {
        let _ = self.requests.send(request);
    }

    fn clipboard(&self, request: ClipboardRequest, files: Vec<String>) {
        let files = files.into_iter().map(PathBuf::from).collect();
        self.request(Request::Clipboard { request, files });
    }
}
