// SPDX-License-Identifier: MPL-2.0

//! Frame timing and clock sync, design document 04.
//!
//! Every frame carries its capture time in host clock microseconds. The client
//! syncs its clock to the host with NTP-style probes over the control channel,
//! so receive, decode, and present times arrive in the host's clock as well.

mod clock;
mod rolling;

pub use clock::{ClockSample, ClockSync};
pub use rolling::{Percentiles, RollingWindow};

/// Times of one frame from capture to present, in host clock microseconds.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct FrameTimeline {
    pub capture_us: u64,
    pub encode_start_us: u64,
    pub encode_end_us: u64,
    pub sent_us: u64,
    pub received_us: u64,
    pub decoded_us: u64,
    pub presented_us: u64,
}

impl FrameTimeline {
    pub fn encode_us(&self) -> u64 {
        self.encode_end_us.saturating_sub(self.encode_start_us)
    }

    pub fn capture_to_send_us(&self) -> u64 {
        self.sent_us.saturating_sub(self.capture_us)
    }

    pub fn capture_to_present_us(&self) -> u64 {
        self.presented_us.saturating_sub(self.capture_us)
    }
}

/// Per-display statistics the host collects for the overlay.
#[derive(Debug)]
pub struct DisplayStats {
    pub encode_us: RollingWindow,
    pub capture_to_send_us: RollingWindow,
    pub capture_to_present_us: RollingWindow,
    pub frame_bytes: RollingWindow,
}

impl DisplayStats {
    pub fn new(window: usize) -> DisplayStats {
        DisplayStats {
            encode_us: RollingWindow::new(window),
            capture_to_send_us: RollingWindow::new(window),
            capture_to_present_us: RollingWindow::new(window),
            frame_bytes: RollingWindow::new(window),
        }
    }

    pub fn record_sent(&mut self, timeline: &FrameTimeline, bytes: usize) {
        self.encode_us.push(timeline.encode_us());
        self.capture_to_send_us.push(timeline.capture_to_send_us());
        self.frame_bytes.push(bytes as u64);
    }

    pub fn record_presented(&mut self, timeline: &FrameTimeline) {
        self.capture_to_present_us.push(timeline.capture_to_present_us());
    }
}
