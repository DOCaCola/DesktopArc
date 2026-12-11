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
//! The low-latency mode works between 10 and 40 ms with a smaller margin,
//! and the user's sync delay adds to the delay to hold sound back for a
//! picture that trails it.
//!
//! The microphone runs the other way. The client's input callback writes
//! mono samples at 48 kHz through `arc_client_write_microphone` into a ring
//! buffer that exists only while the session sends its microphone. The
//! session thread drains it every 10 ms and encodes 10 ms Opus packets.

use std::collections::HashMap;
use std::sync::{LazyLock, Mutex, PoisonError};
use std::time::{Duration, Instant};

use arc_audio::{FRAME_SAMPLES, OpusDecoder, OpusEncoder, SAMPLE_RATE};
use arc_transport::AudioPacket;
use rtrb::{Consumer, Producer, RingBuffer};

const CHANNELS: usize = 2;
/// Interleaved samples in one millisecond.
const SAMPLES_PER_MS: usize = SAMPLE_RATE as usize / 1000 * CHANNELS;
/// Room in the ring buffer, enough for the longest delay and a burst on top.
const RING_MS: usize = 1000;
const DELAY_STEP_MS: usize = 10;
/// Time without an underrun after which the delay shrinks by one step.
const RELAX_AFTER: Duration = Duration::from_secs(30);
/// The longest sync delay a user can set.
const MAX_SYNC_DELAY_MS: u32 = 500;
/// Room for microphone samples the session thread has not encoded yet.
const MICROPHONE_RING_MS: usize = 200;
/// Duration of one microphone packet in microseconds.
const MICROPHONE_PACKET_US: u64 = FRAME_SAMPLES as u64 * 1_000_000 / SAMPLE_RATE as u64;

/// Bounds of the jitter delay, and the margin beyond which sound is skipped.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Buffering {
    min_delay_ms: usize,
    max_delay_ms: usize,
    skip_margin_ms: usize,
}

const NORMAL: Buffering = Buffering { min_delay_ms: 20, max_delay_ms: 80, skip_margin_ms: 40 };
/// For networks with little jitter, where sound trails the host as little as possible.
const LOW_LATENCY: Buffering = Buffering { min_delay_ms: 10, max_delay_ms: 40, skip_margin_ms: 20 };

/// The playout side of every session, read by the clients' audio threads.
/// The session thread only touches the map when a session starts or ends.
static PLAYOUTS: LazyLock<Mutex<HashMap<u64, Playout>>> = LazyLock::new(|| Mutex::new(HashMap::new()));

/// The microphone input of every session that sends its microphone, written
/// by the clients' audio threads. The session thread only touches the map
/// when sending starts or stops.
static MICROPHONES: LazyLock<Mutex<HashMap<u64, Producer<f32>>>> = LazyLock::new(|| Mutex::new(HashMap::new()));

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

/// Passes `frames` mono samples at 48 kHz from the client's microphone to the
/// session and returns the number it took. A session that does not send its
/// microphone takes none, and one that falls behind by more than 200 ms
/// takes only what fits.
///
/// # Safety
/// `samples` must point to `frames` readable floats.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn arc_client_write_microphone(session_id: u64, samples: *const f32, frames: usize) -> usize {
    // The caller guarantees the buffer's size.
    let samples = unsafe { std::slice::from_raw_parts(samples, frames) };
    let mut microphones = MICROPHONES.lock().unwrap_or_else(PoisonError::into_inner);
    let Some(producer) = microphones.get_mut(&session_id) else {
        return 0;
    };
    let count = producer.slots().min(samples.len());
    let mut chunk = producer.write_chunk(count).expect("the count fits");
    let (first, second) = chunk.as_mut_slices();
    first.copy_from_slice(&samples[..first.len()]);
    second.copy_from_slice(&samples[first.len()..count]);
    chunk.commit_all();
    count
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
        PLAYOUTS.lock().unwrap_or_else(PoisonError::into_inner).insert(session_id, Playout::new(consumer));
        Ok(SoundReceiver { session_id, decoder, producer })
    }

    /// Sets the user's sync delay, up to `MAX_SYNC_DELAY_MS`, and the low-latency mode.
    pub(crate) fn set_playout(&self, sync_delay_ms: u32, low_latency: bool) {
        let buffering = if low_latency { LOW_LATENCY } else { NORMAL };
        let mut playouts = PLAYOUTS.lock().unwrap_or_else(PoisonError::into_inner);
        let playout = playouts.get_mut(&self.session_id).expect("the playout lives as long as its receiver");
        playout.configure(sync_delay_ms.min(MAX_SYNC_DELAY_MS) as usize, buffering);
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

/// The session thread's side of the microphone, which exists while the
/// session sends it and encodes what the client recorded.
pub(crate) struct MicrophoneSender {
    session_id: u64,
    encoder: OpusEncoder,
    consumer: Consumer<f32>,
    /// Packets encoded since sending started, which give each packet its capture time.
    packets: u64,
}

impl MicrophoneSender {
    /// Opens the session's microphone input for `arc_client_write_microphone`.
    pub(crate) fn start(session_id: u64) -> anyhow::Result<MicrophoneSender> {
        let encoder = OpusEncoder::microphone()?;
        let (producer, consumer) = RingBuffer::new(MICROPHONE_RING_MS * SAMPLE_RATE as usize / 1000);
        MICROPHONES.lock().unwrap_or_else(PoisonError::into_inner).insert(session_id, producer);
        Ok(MicrophoneSender { session_id, encoder, consumer, packets: 0 })
    }

    /// Encodes the samples recorded since the last call into whole packets.
    pub(crate) fn drain(&mut self) -> anyhow::Result<Vec<AudioPacket>> {
        let chunk = self.consumer.read_chunk(self.consumer.slots()).expect("the slots are available");
        let (first, second) = chunk.as_slices();
        let mut encoded = self.encoder.push(first)?;
        encoded.extend(self.encoder.push(second)?);
        chunk.commit_all();
        let packets = encoded
            .into_iter()
            .map(|data| {
                let capture_us = self.packets * MICROPHONE_PACKET_US;
                self.packets += 1;
                AudioPacket { capture_us, data }
            })
            .collect();
        Ok(packets)
    }
}

impl Drop for MicrophoneSender {
    fn drop(&mut self) {
        MICROPHONES.lock().unwrap_or_else(PoisonError::into_inner).remove(&self.session_id);
    }
}

struct Playout {
    consumer: Consumer<f32>,
    buffering: Buffering,
    /// The jitter delay, which follows underruns.
    delay_ms: usize,
    /// The user's delay on top of the jitter delay.
    sync_delay_ms: usize,
    /// False while the buffer fills up to the delay.
    playing: bool,
    /// Time of the last underrun or delay change.
    steady_since: Instant,
}

impl Playout {
    fn new(consumer: Consumer<f32>) -> Playout {
        Playout {
            consumer,
            buffering: NORMAL,
            delay_ms: NORMAL.min_delay_ms,
            sync_delay_ms: 0,
            playing: false,
            steady_since: Instant::now(),
        }
    }

    /// A longer sync delay pauses playout until the buffer holds it. A
    /// shorter one skips the sound in between.
    fn configure(&mut self, sync_delay_ms: usize, buffering: Buffering) {
        if sync_delay_ms > self.sync_delay_ms {
            self.playing = false;
        }
        self.sync_delay_ms = sync_delay_ms;
        self.buffering = buffering;
        self.delay_ms = self.delay_ms.clamp(buffering.min_delay_ms, buffering.max_delay_ms);
    }

    /// Returns the number of samples that carry sound.
    fn read(&mut self, out: &mut [f32]) -> usize {
        let delay = (self.delay_ms + self.sync_delay_ms) * SAMPLES_PER_MS;
        if !self.playing && self.consumer.slots() < delay {
            out.fill(0.0);
            return 0;
        }
        self.playing = true;

        let excess = self.consumer.slots().saturating_sub(delay + self.buffering.skip_margin_ms * SAMPLES_PER_MS);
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
            self.delay_ms = (self.delay_ms + DELAY_STEP_MS).min(self.buffering.max_delay_ms);
            self.steady_since = Instant::now();
        } else if self.delay_ms > self.buffering.min_delay_ms && self.steady_since.elapsed() >= RELAX_AFTER {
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
        (producer, Playout::new(consumer))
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
        assert_eq!(left_ms, NORMAL.min_delay_ms + NORMAL.skip_margin_ms - 10);
    }

    #[test]
    fn a_longer_sync_delay_waits_for_the_buffer_to_hold_it() {
        let (mut producer, mut playout) = playout();
        let mut out = vec![0.0; 10 * SAMPLES_PER_MS];
        push_ms(&mut producer, 40);
        assert_eq!(playout.read(&mut out), out.len());
        playout.configure(100, LOW_LATENCY);
        assert_eq!(playout.read(&mut out), 0);
        push_ms(&mut producer, 90);
        assert_eq!(playout.read(&mut out), out.len());
    }

    #[test]
    fn the_microphone_encodes_whole_packets_while_it_runs() {
        let session_id = u64::MAX;
        let samples = vec![0.1; FRAME_SAMPLES * 2 + 100];
        let write =
            |samples: &[f32]| unsafe { arc_client_write_microphone(session_id, samples.as_ptr(), samples.len()) };

        let mut microphone = MicrophoneSender::start(session_id).expect("the encoder starts");
        assert_eq!(write(&samples), samples.len());
        let packets = microphone.drain().expect("the samples encode");
        let capture_times: Vec<u64> = packets.iter().map(|packet| packet.capture_us).collect();
        assert_eq!(capture_times, [0, 10_000]);

        drop(microphone);
        assert_eq!(write(&samples), 0);
    }
}
