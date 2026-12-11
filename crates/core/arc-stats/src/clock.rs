// SPDX-License-Identifier: MPL-2.0

/// One probe exchange. `t0` and `t3` are client times, `t1` and `t2` host times, in microseconds.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ClockSample {
    pub client_send_us: u64,
    pub host_receive_us: u64,
    pub host_send_us: u64,
    pub client_receive_us: u64,
}

impl ClockSample {
    /// Host clock minus client clock.
    pub fn offset_us(&self) -> i64 {
        let forward = self.host_receive_us as i64 - self.client_send_us as i64;
        let backward = self.host_send_us as i64 - self.client_receive_us as i64;
        (forward + backward) / 2
    }

    pub fn round_trip_us(&self) -> u64 {
        let total = self.client_receive_us.saturating_sub(self.client_send_us);
        let host_time = self.host_send_us.saturating_sub(self.host_receive_us);
        total.saturating_sub(host_time)
    }
}

/// Clock offset estimate on the client. The sample with the lowest round trip
/// among the recent ones gives the offset, because queuing delay on either
/// path skews the others.
#[derive(Debug)]
pub struct ClockSync {
    samples: Vec<ClockSample>,
    capacity: usize,
}

impl ClockSync {
    pub fn new(capacity: usize) -> ClockSync {
        ClockSync { samples: Vec::with_capacity(capacity), capacity }
    }

    pub fn add(&mut self, sample: ClockSample) {
        if self.samples.len() == self.capacity {
            self.samples.remove(0);
        }
        self.samples.push(sample);
    }

    pub fn offset_us(&self) -> Option<i64> {
        self.samples.iter().min_by_key(|sample| sample.round_trip_us()).map(ClockSample::offset_us)
    }

    /// Converts a client time to host time.
    pub fn to_host_us(&self, client_us: u64) -> Option<u64> {
        self.offset_us().map(|offset| client_us.saturating_add_signed(offset))
    }
}
