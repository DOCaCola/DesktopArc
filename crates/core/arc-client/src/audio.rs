// SPDX-License-Identifier: MPL-2.0

//! Host sound for the native clients, design document 13.
//!
//! The session thread decodes Opus into a lock-free ring buffer. The client's
//! audio output pulls interleaved stereo at 48 kHz through
//! `arc_client_read_audio`, declared in `include/arc_client.h`, from its
//! real-time render callback. The playout side holds back sound until the
//! buffer reaches its delay, starting at 20 ms. Each underrun adds 10 ms up
//! to 80 ms, and 30 seconds without one take 10 ms off again. Sound that
//! piles up beyond the delay is skipped, so latency stays low after a burst.

use std::collections::HashMap;
use std::sync::{LazyLock, Mutex, PoisonError};
use std::time::{Duration, Instant};

use arc_audio::{OpusDecoder, SAMPLE_RATE};
use rtrb::{Consumer, Producer, RingBuffer};

const CHANNELS: usize = 2;
/// Interleaved samples in one millisecond.
const SAMPLES_PER_MS: usize = SAMPLE_RATE as usize / 1000 * CHANNELS;
/// Room in the ring buffer, enough for any delay and a burst on top.
const RING_MS: usize = 500;
const MIN_DELAY_MS: usize = 20;
const MAX_DELAY_MS: usize = 80;
const DELAY_STEP_MS: usize = 10;
/// Sound beyond the delay plus this margin is skipped.
const SKIP_MARGIN_MS: usize = 40;
/// Time without an underrun after which the delay shrinks by one step.
const RELAX_AFTER: Duration = Duration::from_secs(30);

/// The playout side of every session, read by the clients' audio threads.
/// The session thread only touches the map when a session starts or ends.
static PLAYOUTS: LazyLock<Mutex<HashMap<u64, Playout>>> = LazyLock::new(|| Mutex::new(HashMap::new()));

/// Fills `frames` stereo frames of `out`, 2 × `frames` floats, with the
/// session's host sound, and the rest with silence. Returns the number of
/// frames that carry sound. A session without sound, or one that ended, gives
/// silence.
///
/// # Safety
/// `out` must point to `2 * frames` writable floats.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn arc_client_read_audio(session_id: u64, out: *mut f32, frames: usize) -> usize {
    // The caller guarantees the buffer's size.
    let out = unsafe { std::slice::from_raw_parts_mut(out, frames * CHANNELS) };
    let mut playouts = PLAYOUTS.lock().unwrap_or_else(PoisonError::into_inner);
    match playouts.get_mut(&session_id) {
        Some(playout) => playout.read(out) / CHANNELS,
        None => {
            out.fill(0.0);
            0
        }
    }
}

/// The session thread's side, which decodes packets into the ring buffer.
pub(crate) struct SoundReceiver {
    session_id: u64,
    decoder: OpusDecoder,
    producer: Producer<f32>,
}

impl SoundReceiver {
    pub(crate) fn new(session_id: u64) -> anyhow::Result<SoundReceiver> {
        let decoder = OpusDecoder::new(CHANNELS as u16)?;
        let (producer, consumer) = RingBuffer::new(RING_MS * SAMPLES_PER_MS);
        let playout = Playout { consumer, delay_ms: MIN_DELAY_MS, playing: false, steady_since: Instant::now() };
        PLAYOUTS.lock().unwrap_or_else(PoisonError::into_inner).insert(session_id, playout);
        Ok(SoundReceiver { session_id, decoder, producer })
    }

    /// Decodes one packet. After a loss, Opus conceals one frame first.
    pub(crate) fn receive(&mut self, contiguous: bool, packet: &[u8]) {
        if !contiguous {
            self.decode(&[]);
        }
        self.decode(packet);
    }

    fn decode(&mut self, packet: &[u8]) {
        let samples = match self.decoder.decode(packet) {
            Ok(samples) => samples,
            Err(error) => {
                tracing::debug!(%error, "sound packet does not decode");
                return;
            }
        };
        // A full buffer means nobody plays the sound, so the samples go.
        if let Ok(mut chunk) = self.producer.write_chunk(samples.len()) {
            let (first, second) = chunk.as_mut_slices();
            first.copy_from_slice(&samples[..first.len()]);
            second.copy_from_slice(&samples[first.len()..]);
            chunk.commit_all();
        }
    }
}

impl Drop for SoundReceiver {
    fn drop(&mut self) {
        PLAYOUTS.lock().unwrap_or_else(PoisonError::into_inner).remove(&self.session_id);
    }
}

struct Playout {
    consumer: Consumer<f32>,
    delay_ms: usize,
    /// False while the buffer fills up to the delay.
    playing: bool,
    /// Time of the last underrun or delay change.
    steady_since: Instant,
}

impl Playout {
    /// Returns the number of samples that carry sound.
    fn read(&mut self, out: &mut [f32]) -> usize {
        let delay = self.delay_ms * SAMPLES_PER_MS;
        if !self.playing && self.consumer.slots() < delay {
            out.fill(0.0);
            return 0;
        }
        self.playing = true;

        let excess = self.consumer.slots().saturating_sub(delay + SKIP_MARGIN_MS * SAMPLES_PER_MS);
        if excess > 0 {
            self.consumer.read_chunk(excess).expect("the excess is available").commit_all();
        }

        let count = self.consumer.slots().min(out.len());
        let chunk = self.consumer.read_chunk(count).expect("the count is available");
        let (first, second) = chunk.as_slices();
        out[..first.len()].copy_from_slice(first);
        out[first.len()..count].copy_from_slice(second);
        chunk.commit_all();
        out[count..].fill(0.0);

        if count < out.len() {
            self.playing = false;
            self.delay_ms = (self.delay_ms + DELAY_STEP_MS).min(MAX_DELAY_MS);
            self.steady_since = Instant::now();
        } else if self.delay_ms > MIN_DELAY_MS && self.steady_since.elapsed() >= RELAX_AFTER {
            self.delay_ms -= DELAY_STEP_MS;
            self.steady_since = Instant::now();
        }
        count
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn playout() -> (Producer<f32>, Playout) {
        let (producer, consumer) = RingBuffer::new(RING_MS * SAMPLES_PER_MS);
        (producer, Playout { consumer, delay_ms: MIN_DELAY_MS, playing: false, steady_since: Instant::now() })
    }

    fn push_ms(producer: &mut Producer<f32>, ms: usize) {
        for _ in 0..ms * SAMPLES_PER_MS {
            producer.push(0.5).expect("room in the ring");
        }
    }

    #[test]
    fn waits_for_the_delay_then_plays() {
        let (mut producer, mut playout) = playout();
        let mut out = vec![1.0; 10 * SAMPLES_PER_MS];
        push_ms(&mut producer, 10);
        assert_eq!(playout.read(&mut out), 0);
        assert!(out.iter().all(|&sample| sample == 0.0));
        push_ms(&mut producer, 10);
        assert_eq!(playout.read(&mut out), out.len());
        assert!(out.iter().all(|&sample| sample == 0.5));
    }

    #[test]
    fn an_underrun_raises_the_delay() {
        let (mut producer, mut playout) = playout();
        let mut out = vec![0.0; 30 * SAMPLES_PER_MS];
        push_ms(&mut producer, 20);
        assert_eq!(playout.read(&mut out), 20 * SAMPLES_PER_MS);
        assert_eq!(playout.delay_ms, 30);
        assert!(!playout.playing);
    }

    #[test]
    fn sound_beyond_the_margin_is_skipped() {
        let (mut producer, mut playout) = playout();
        let mut out = vec![0.0; 10 * SAMPLES_PER_MS];
        push_ms(&mut producer, 200);
        playout.read(&mut out);
        let left_ms = playout.consumer.slots() / SAMPLES_PER_MS;
        assert_eq!(left_ms, MIN_DELAY_MS + SKIP_MARGIN_MS - 10);
    }
}
