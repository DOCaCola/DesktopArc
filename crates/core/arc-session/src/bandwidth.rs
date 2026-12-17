// SPDX-License-Identifier: MPL-2.0

//! Bitrate targets from the stream settings, design document 13.

use arc_proto::v1::{BandwidthMode, StreamSettings};

/// Range of the automatic mode. The minimum is the floor of the bandwidth
/// estimator, so the encoders never target more than the pacer sends.
pub const AUTOMATIC_MIN_KBPS: u32 = 300;
pub const AUTOMATIC_MAX_KBPS: u32 = 50_000;

/// Smallest limit or fixed rate the user can set.
const USER_MIN_KBPS: u32 = 1_000;

/// Share of the estimate the encoders target in the automatic modes.
const ESTIMATE_SHARE: f64 = 0.9;

/// Total rate for all video and audio of a session.
pub fn session_target_kbps(settings: &StreamSettings, estimate_kbps: u32) -> u32 {
    let automatic = ((estimate_kbps as f64 * ESTIMATE_SHARE) as u32).clamp(AUTOMATIC_MIN_KBPS, AUTOMATIC_MAX_KBPS);
    match BandwidthMode::try_from(settings.bandwidth_mode).unwrap_or(BandwidthMode::Automatic) {
        BandwidthMode::AutomaticWithLimit => automatic.min(settings.bandwidth_kbps.max(USER_MIN_KBPS)),
        BandwidthMode::Fixed => settings.bandwidth_kbps.max(USER_MIN_KBPS),
        BandwidthMode::Automatic | BandwidthMode::Unspecified => automatic,
    }
}

/// Rate the bandwidth estimator probes toward.
pub fn desired_kbps(settings: &StreamSettings) -> u32 {
    match BandwidthMode::try_from(settings.bandwidth_mode).unwrap_or(BandwidthMode::Automatic) {
        BandwidthMode::AutomaticWithLimit | BandwidthMode::Fixed => settings.bandwidth_kbps.max(USER_MIN_KBPS),
        BandwidthMode::Automatic | BandwidthMode::Unspecified => AUTOMATIC_MAX_KBPS,
    }
}

/// Encoder target per display after the audio track takes its share.
pub fn per_display_kbps(session_kbps: u32, audio_kbps: u32, displays: u32) -> u32 {
    let video = session_kbps.saturating_sub(audio_kbps).max(AUTOMATIC_MIN_KBPS / 2);
    video / displays.max(1)
}
