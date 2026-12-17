// SPDX-License-Identifier: MPL-2.0

//! What the sender reports at the end of a scene, and the receiver's
//! statistics per phase.

use serde::{Deserialize, Serialize};

use crate::scene::Activity;

/// Shortest gap between two shown frames during motion that counts as a
/// freeze.
const FREEZE_MS: f64 = 180.0;

/// How often the age of the shown picture is sampled during motion.
const SCREEN_AGE_STEP_US: usize = 1000;

#[derive(Debug, Serialize, Deserialize)]
pub struct SenderReport {
    pub scene: String,
    pub phases: Vec<SenderPhase>,
    pub seconds: Vec<Second>,
}

#[derive(Debug, Default, Serialize, Deserialize)]
pub struct SenderPhase {
    pub name: String,
    pub activity: Option<Activity>,
    pub start_us: u64,
    pub end_us: u64,
    pub frames: u32,
    pub bytes: u64,
    pub keyframes: u32,
    pub keyframe_requests: u32,
    pub largest_frame: usize,
    /// Time capture spent paused by the send budget.
    pub paused_ms: f64,
}

/// The sender's state over one second.
#[derive(Debug, Serialize, Deserialize)]
pub struct Second {
    pub second: u32,
    pub estimate_kbps: u32,
    pub target_kbps: u32,
    pub frames: u32,
    pub kbps: u32,
    pub paused_ms: f64,
    pub round_trip_ms: Option<f64>,
    pub egress_loss: Option<f32>,
}

/// A frame as it reached the receiver.
pub struct Arrival {
    pub phase: usize,
    pub sent_us: u64,
    pub arrived_us: u64,
    /// The client would decode and show it, since nothing was lost before it
    /// since the last keyframe.
    pub shown: bool,
}

#[derive(Debug, Serialize, Deserialize)]
pub struct PhaseResult {
    pub name: String,
    pub activity: Option<Activity>,
    pub seconds: f64,
    pub frames_sent: u32,
    pub frames_arrived: usize,
    pub frames_shown: usize,
    pub shown_fps: f64,
    pub sent_mbps: f64,
    pub keyframes: u32,
    pub keyframe_requests: u32,
    pub largest_frame_kb: f64,
    pub paused_share: f64,
    pub mean_estimate_kbps: f64,
    pub mean_target_kbps: f64,
    pub latency_ms: Percentiles,
    /// How long ago the newest shown frame was captured, sampled throughout
    /// a motion phase. Lost and late frames count as waiting time here,
    /// which the latency of shown frames leaves out.
    pub screen_age_ms: Option<Percentiles>,
    /// Gaps between shown frames, for motion phases.
    pub interval_ms: Option<Percentiles>,
    pub freezes: usize,
    pub frozen_ms: f64,
}

#[derive(Debug, Default, Serialize, Deserialize)]
pub struct Percentiles {
    pub mean: f64,
    pub p50: f64,
    pub p95: f64,
    pub p99: f64,
    pub max: f64,
}

impl Percentiles {
    fn of(mut values: Vec<f64>) -> Percentiles {
        if values.is_empty() {
            return Percentiles::default();
        }
        let mean = values.iter().sum::<f64>() / values.len() as f64;
        values.sort_by(f64::total_cmp);
        let at = |share: f64| values[((values.len() - 1) as f64 * share).round() as usize];
        Percentiles { mean, p50: at(0.5), p95: at(0.95), p99: at(0.99), max: at(1.0) }
    }
}

/// The age of the shown picture at every sample of a phase. The screen is
/// current until the phase starts, so the age counts from the later of the
/// phase start and the capture of the newest shown frame.
fn screen_ages(arrivals: &[Arrival], phase: &SenderPhase) -> Vec<f64> {
    let mut shown: Vec<&Arrival> = arrivals.iter().filter(|arrival| arrival.shown).collect();
    shown.sort_by_key(|arrival| arrival.arrived_us);
    let mut next = 0;
    let mut current_since_us = phase.start_us;
    (phase.start_us..phase.end_us)
        .step_by(SCREEN_AGE_STEP_US)
        .map(|at_us| {
            while next < shown.len() && shown[next].arrived_us <= at_us {
                current_since_us = current_since_us.max(shown[next].sent_us);
                next += 1;
            }
            (at_us - current_since_us) as f64 / 1000.0
        })
        .collect()
}

pub fn phase_results(sender: &SenderReport, arrivals: &[Arrival]) -> Vec<PhaseResult> {
    sender
        .phases
        .iter()
        .enumerate()
        .map(|(index, phase)| {
            let seconds = (phase.end_us - phase.start_us) as f64 / 1e6;
            let arrived: Vec<&Arrival> = arrivals.iter().filter(|arrival| arrival.phase == index).collect();
            let shown: Vec<&Arrival> = arrived.iter().copied().filter(|arrival| arrival.shown).collect();
            let latency = shown.iter().map(|arrival| (arrival.arrived_us - arrival.sent_us) as f64 / 1000.0).collect();
            let motion = phase.activity.is_some_and(|activity| activity != Activity::Idle);
            let mut times: Vec<f64> = shown.iter().map(|arrival| arrival.arrived_us as f64 / 1000.0).collect();
            times.sort_by(f64::total_cmp);
            let intervals: Vec<f64> = times.windows(2).map(|pair| pair[1] - pair[0]).collect();
            let freezes: Vec<f64> = intervals.iter().copied().filter(|gap| *gap >= FREEZE_MS).collect();
            let in_phase = |second: u32| {
                let at = second as u64 * 1_000_000 + sender.phases[0].start_us;
                at >= phase.start_us && at < phase.end_us
            };
            let samples: Vec<&Second> = sender.seconds.iter().filter(|sample| in_phase(sample.second)).collect();
            let mean = |value: fn(&Second) -> u32| {
                samples.iter().map(|sample| value(sample) as f64).sum::<f64>() / samples.len().max(1) as f64
            };
            PhaseResult {
                name: phase.name.clone(),
                activity: phase.activity,
                seconds,
                frames_sent: phase.frames,
                frames_arrived: arrived.len(),
                frames_shown: shown.len(),
                shown_fps: shown.len() as f64 / seconds,
                sent_mbps: phase.bytes as f64 * 8.0 / seconds / 1e6,
                keyframes: phase.keyframes,
                keyframe_requests: phase.keyframe_requests,
                largest_frame_kb: phase.largest_frame as f64 / 1000.0,
                paused_share: phase.paused_ms / 1000.0 / seconds,
                mean_estimate_kbps: mean(|sample| sample.estimate_kbps),
                mean_target_kbps: mean(|sample| sample.target_kbps),
                latency_ms: Percentiles::of(latency),
                screen_age_ms: motion.then(|| Percentiles::of(screen_ages(arrivals, phase))),
                interval_ms: motion.then(|| Percentiles::of(intervals)),
                freezes: if motion { freezes.len() } else { 0 },
                frozen_ms: if motion { freezes.iter().fold(0.0, |total, gap| total + gap) } else { 0.0 },
            }
        })
        .collect()
}
