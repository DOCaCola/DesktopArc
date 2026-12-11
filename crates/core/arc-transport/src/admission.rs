// SPDX-License-Identifier: MPL-2.0

use std::time::{Duration, Instant};

/// Frame admission from a send budget, design document 04.
///
/// The budget fills at the estimated rate and every sent frame spends its
/// size. When frames outrun the estimate, the debt stands for a queue in the
/// network, and capture pauses until the budget recovers. This follows
/// screen-relay's design, where a standing queue pauses capture.
#[derive(Debug)]
pub struct SendBudget {
    bytes_per_second: f64,
    level: f64,
    last_refill: Instant,
    paused: bool,
}

/// Debt that pauses capture, as time at the estimated rate.
const PAUSE_DEBT: Duration = Duration::from_millis(50);

/// Largest saved-up budget, as time at the estimated rate. It lets a
/// keyframe after an idle period go out without pausing capture.
const BURST: Duration = Duration::from_millis(100);

impl SendBudget {
    pub fn new(bitrate_kbps: u32, now: Instant) -> SendBudget {
        SendBudget { bytes_per_second: kbps_to_bytes(bitrate_kbps), level: 0.0, last_refill: now, paused: false }
    }

    pub fn set_rate(&mut self, bitrate_kbps: u32, now: Instant) {
        self.refill(now);
        self.bytes_per_second = kbps_to_bytes(bitrate_kbps);
    }

    /// Spends a sent frame. Returns the new state when capture has to pause.
    pub fn spend(&mut self, bytes: usize, now: Instant) -> Option<bool> {
        self.refill(now);
        self.level -= bytes as f64;
        let limit = -self.bytes_per_second * PAUSE_DEBT.as_secs_f64();
        if !self.paused && self.level < limit {
            self.paused = true;
            return Some(true);
        }
        None
    }

    /// Refills the budget. Returns the new state when capture may resume.
    pub fn poll(&mut self, now: Instant) -> Option<bool> {
        self.refill(now);
        if self.paused && self.level >= 0.0 {
            self.paused = false;
            return Some(false);
        }
        None
    }

    /// When a paused budget is due to recover. A new estimate or a sent frame
    /// refills the budget too, so it can be due already before `poll` resumes it.
    pub fn resume_at(&self) -> Option<Instant> {
        if !self.paused || self.bytes_per_second <= 0.0 {
            return None;
        }
        let debt = (-self.level).max(0.0);
        let wait = Duration::from_secs_f64(debt / self.bytes_per_second);
        Some(self.last_refill + wait)
    }

    fn refill(&mut self, now: Instant) {
        let elapsed = now.saturating_duration_since(self.last_refill).as_secs_f64();
        let burst = self.bytes_per_second * BURST.as_secs_f64();
        self.level = (self.level + self.bytes_per_second * elapsed).min(burst);
        self.last_refill = now;
    }
}

fn kbps_to_bytes(kbps: u32) -> f64 {
    kbps as f64 * 1000.0 / 8.0
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A new estimate can refill a paused budget before the timeout polls it,
    /// as after a keyframe when video resumes.
    #[test]
    fn a_budget_refilled_by_a_new_rate_is_due_at_once() {
        let start = Instant::now();
        let mut budget = SendBudget::new(8_000, start);
        assert_eq!(budget.spend(200_000, start), Some(true));
        let later = start + Duration::from_secs(1);
        budget.set_rate(8_000, later);
        assert_eq!(budget.resume_at(), Some(later));
        assert_eq!(budget.poll(later), Some(false));
    }
}
