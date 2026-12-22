// SPDX-License-Identifier: MPL-2.0

//! Scenes as phases of screen activity, and a model of the host's encoder
//! that turns activity and the encoder target into frame sizes.

use std::time::{Duration, Instant};

use rand::rngs::StdRng;
use rand::{Rng, SeedableRng};
use serde::{Deserialize, Serialize};

pub const FRAME_RATE: f64 = 60.0;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum Activity {
    /// A still screen with a small change twice a second, such as a cursor
    /// blink or a clock.
    Idle,
    /// Typing and small updates, with a menu or another window now and then.
    Work,
    /// Scrolling text, which changes most of the screen in every frame.
    Scroll,
    /// Full-screen video.
    Video,
}

pub struct Phase {
    pub name: String,
    pub activity: Activity,
    pub duration: Duration,
}

pub fn scene(name: &str) -> anyhow::Result<Vec<Phase>> {
    let phases: &[(&str, Activity, u64)] = match name {
        "standard" => &[
            ("idle", Activity::Idle, 8),
            ("scroll", Activity::Scroll, 12),
            ("still after scrolling", Activity::Idle, 6),
            ("video", Activity::Video, 12),
            ("still after video", Activity::Idle, 4),
        ],
        "scroll" => &[("idle", Activity::Idle, 4), ("scroll", Activity::Scroll, 30), ("still", Activity::Idle, 4)],
        "video" => &[("idle", Activity::Idle, 4), ("video", Activity::Video, 30), ("still", Activity::Idle, 4)],
        // Desktop work between short scrolls, which rarely uses the estimate.
        "desktop" => &[
            ("idle", Activity::Idle, 8),
            ("scroll", Activity::Scroll, 2),
            ("work", Activity::Work, 15),
            ("scroll again", Activity::Scroll, 2),
            ("more work", Activity::Work, 15),
            ("last scroll", Activity::Scroll, 2),
            ("still", Activity::Idle, 4),
        ],
        _ => anyhow::bail!("unknown scene {name}, known are standard, scroll, video, and desktop"),
    };
    Ok(phases
        .iter()
        .map(|(name, activity, seconds)| Phase {
            name: name.to_string(),
            activity: *activity,
            duration: Duration::from_secs(*seconds),
        })
        .collect())
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FrameKind {
    Keyframe,
    /// The first changed frame after a still screen or a capture pause.
    MotionStart,
    Motion,
    /// A small change on a still screen.
    Change,
    /// A menu or another window during desktop work.
    Window,
    /// The still screen again at a higher rate, so text turns sharp.
    Refinement,
}

/// Ticks between the small changes of a still screen.
const IDLE_CHANGE_TICKS: u64 = 30;
/// Ticks between the small updates of desktop work.
const WORK_CHANGE_TICKS: u64 = 4;
/// Ticks between two windows or menus of desktop work.
const WINDOW_TICKS: u64 = 120;

/// Time without a frame before the refinement frame, as in the agent.
const REFINEMENT_DELAY: Duration = Duration::from_millis(250);

// Frame sizes, from the per-frame budget of the encoder target and a floor
// that the content needs at any target. A target too low for the content
// makes the host's encoders overshoot, which the floors stand for. In a
// session at 2560 x 1440 with AV1 and targets of 1.5 to 5 Mbps, the frames
// that paused capture were 20 to 336 KB with a median near 80 KB, and the
// first keyframe was 233 KB. Keyframes and refinement frames also stop
// growing with the target once they hold all detail of the content, and no
// changed frame grows past the size of a keyframe.
const KEYFRAME_BUDGETS: f64 = 10.0;
const KEYFRAME_FLOOR: f64 = 200_000.0;
const KEYFRAME_CEILING: f64 = 300_000.0;
const SCROLL_FLOOR: f64 = 30_000.0;
const VIDEO_FLOOR: f64 = 30_000.0;
/// Spread of the floors as the sigma of a log-normal factor.
const SCROLL_SPREAD: f64 = 0.9;
const VIDEO_SPREAD: f64 = 0.5;
const MOTION_START_FACTOR: f64 = 3.0;
const CHANGE_BYTES: f64 = 1_500.0;
// Desktop work sent 0.2 to 1.3 Mbps in a session at 1512 x 950 with AV1,
// with frames of 32 to 85 KB when a menu or a window appeared.
const WORK_CHANGE_BYTES: f64 = 4_000.0;
const WORK_CHANGE_SPREAD: f64 = 0.8;
const WINDOW_BYTES: f64 = 60_000.0;
/// The agent encodes the refinement frame at 16 times the target.
const REFINEMENT_BUDGETS: f64 = 16.0;
/// Detail a refinement frame adds after motion, and after a small change.
const MOTION_DETAIL: f64 = 60_000.0;
const CHANGE_DETAIL: f64 = 4_000.0;

pub struct Encoder {
    rng: StdRng,
    keyframe_pending: bool,
    /// The screen changed while capture was paused.
    change_pending: bool,
    last_frame: Option<Instant>,
    last_activity: Activity,
    /// Bytes of detail the frames since the last refinement left out.
    missing_detail: f64,
}

impl Encoder {
    pub fn new(seed: u64) -> Encoder {
        Encoder {
            rng: StdRng::seed_from_u64(seed),
            keyframe_pending: true,
            change_pending: false,
            last_frame: None,
            last_activity: Activity::Idle,
            missing_detail: 0.0,
        }
    }

    pub fn request_keyframe(&mut self) {
        self.keyframe_pending = true;
    }

    /// Notes a change of the screen while capture is paused.
    pub fn skip(&mut self, activity: Activity, tick: u64) {
        if changed(activity, tick) {
            self.change_pending = true;
            self.last_activity = Activity::Idle;
        }
    }

    /// The frame of one capture tick, or none when nothing needs encoding.
    pub fn encode(
        &mut self,
        activity: Activity,
        tick: u64,
        target_kbps: u32,
        now: Instant,
    ) -> Option<(FrameKind, usize)> {
        let budget = target_kbps as f64 * 1000.0 / 8.0 / FRAME_RATE;
        let changed = changed(activity, tick) || self.change_pending;
        let quiet = self.last_frame.is_some_and(|last| now - last >= REFINEMENT_DELAY);
        let (kind, bytes) = if self.keyframe_pending {
            let bytes = (budget * KEYFRAME_BUDGETS).clamp(KEYFRAME_FLOOR, KEYFRAME_CEILING);
            (FrameKind::Keyframe, bytes * self.noise(0.15))
        } else if changed && activity == Activity::Work {
            self.missing_detail = self.missing_detail.max(CHANGE_DETAIL);
            if tick % WINDOW_TICKS == 0 {
                (FrameKind::Window, WINDOW_BYTES * self.noise(0.3))
            } else {
                (FrameKind::Change, WORK_CHANGE_BYTES * self.noise(WORK_CHANGE_SPREAD))
            }
        } else if changed && activity != Activity::Idle {
            let (floor, spread) =
                if activity == Activity::Scroll { (SCROLL_FLOOR, SCROLL_SPREAD) } else { (VIDEO_FLOOR, VIDEO_SPREAD) };
            let bytes = (budget * self.noise(0.4)).max(floor * self.noise(spread));
            self.missing_detail = MOTION_DETAIL;
            let (kind, bytes) = if matches!(self.last_activity, Activity::Idle | Activity::Work) {
                (FrameKind::MotionStart, bytes * MOTION_START_FACTOR)
            } else {
                (FrameKind::Motion, bytes)
            };
            (kind, bytes.min(KEYFRAME_CEILING))
        } else if changed {
            self.missing_detail = self.missing_detail.max(CHANGE_DETAIL);
            (FrameKind::Change, CHANGE_BYTES * self.noise(0.3))
        } else if quiet && self.missing_detail > 0.0 {
            let bytes = (budget * REFINEMENT_BUDGETS).min(self.missing_detail);
            self.missing_detail = 0.0;
            (FrameKind::Refinement, bytes)
        } else {
            return None;
        };
        self.keyframe_pending = false;
        self.change_pending = false;
        self.last_frame = Some(now);
        self.last_activity = activity;
        if kind == FrameKind::Keyframe {
            self.missing_detail = 0.0;
        }
        Some((kind, bytes as usize))
    }

    /// A factor with mean 1 from a log-normal distribution.
    fn noise(&mut self, sigma: f64) -> f64 {
        let u1: f64 = self.rng.r#gen::<f64>().max(f64::MIN_POSITIVE);
        let u2: f64 = self.rng.r#gen();
        let normal = (-2.0 * u1.ln()).sqrt() * (2.0 * std::f64::consts::PI * u2).cos();
        (sigma * normal - sigma * sigma / 2.0).exp()
    }
}

fn changed(activity: Activity, tick: u64) -> bool {
    match activity {
        Activity::Idle => tick % IDLE_CHANGE_TICKS == 0,
        Activity::Work => tick % WORK_CHANGE_TICKS == 0,
        Activity::Scroll | Activity::Video => true,
    }
}

/// Text that the receiver reads back from a frame, after the Annex B start
/// code and the NAL unit header. It holds no zero bytes, so the packetizer
/// finds no start code inside the frame.
pub fn payload(frame: u32, phase: usize, sent_us: u64, bytes: usize, keyframe: bool) -> Vec<u8> {
    let nal_header = if keyframe { 0x65 } else { 0x41 };
    let mut data = vec![0, 0, 0, 1, nal_header];
    data.extend_from_slice(format!("ALS {frame:08x} {phase:02x} {sent_us:016x} ;").as_bytes());
    data.resize(bytes.max(data.len()), 0x55);
    data
}

pub struct Stamp {
    pub phase: usize,
    pub sent_us: u64,
}

pub fn read_payload(data: &[u8]) -> Option<Stamp> {
    let start = data.windows(4).position(|window| window == b"ALS ")?;
    let text = std::str::from_utf8(data.get(start + 4..start + 4 + 28)?).ok()?;
    let mut fields = text.split(' ');
    fields.next()?;
    Some(Stamp {
        phase: usize::from_str_radix(fields.next()?, 16).ok()?,
        sent_us: u64::from_str_radix(fields.next()?, 16).ok()?,
    })
}
