// SPDX-License-Identifier: MPL-2.0

//! Monotonic clock in microseconds from the performance counter. The counter
//! is system-wide, so timestamps from the agent and the service compare directly.

use std::sync::OnceLock;

use windows::Win32::System::Performance::{QueryPerformanceCounter, QueryPerformanceFrequency};

fn frequency() -> u64 {
    static FREQUENCY: OnceLock<u64> = OnceLock::new();
    *FREQUENCY.get_or_init(|| {
        let mut frequency = 0i64;
        unsafe { QueryPerformanceFrequency(&mut frequency) }
            .expect("the performance counter exists on every supported Windows release");
        frequency as u64
    })
}

pub fn now_micros() -> u64 {
    let mut counter = 0i64;
    unsafe { QueryPerformanceCounter(&mut counter) }
        .expect("the performance counter exists on every supported Windows release");
    (counter as u128 * 1_000_000 / frequency() as u128) as u64
}
