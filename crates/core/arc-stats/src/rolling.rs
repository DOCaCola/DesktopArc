// SPDX-License-Identifier: MPL-2.0

use std::collections::VecDeque;

/// The most recent values of one measurement.
#[derive(Debug)]
pub struct RollingWindow {
    values: VecDeque<u64>,
    capacity: usize,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Percentiles {
    pub p50: u64,
    pub p95: u64,
    pub p99: u64,
    pub max: u64,
}

impl RollingWindow {
    pub fn new(capacity: usize) -> RollingWindow {
        RollingWindow { values: VecDeque::with_capacity(capacity), capacity }
    }

    pub fn push(&mut self, value: u64) {
        if self.values.len() == self.capacity {
            self.values.pop_front();
        }
        self.values.push_back(value);
    }

    pub fn len(&self) -> usize {
        self.values.len()
    }

    pub fn is_empty(&self) -> bool {
        self.values.is_empty()
    }

    pub fn sum(&self) -> u64 {
        self.values.iter().sum()
    }

    pub fn percentiles(&self) -> Percentiles {
        if self.values.is_empty() {
            return Percentiles::default();
        }
        let mut sorted: Vec<u64> = self.values.iter().copied().collect();
        sorted.sort_unstable();
        let at = |fraction: f64| sorted[((sorted.len() - 1) as f64 * fraction).round() as usize];
        Percentiles { p50: at(0.50), p95: at(0.95), p99: at(0.99), max: *sorted.last().expect("not empty") }
    }
}
