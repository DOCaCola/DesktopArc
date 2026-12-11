// SPDX-License-Identifier: MPL-2.0

//! The client microphone into a virtual audio cable, design document 13.
//!
//! The service passes on the client's mono Opus packets. The playback thread
//! decodes them and plays them into the cable's render side, and apps on the
//! host record them from its capture side. Windows converts the 48 kHz mono
//! float samples to the cable's format.

use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread::JoinHandle;
use std::time::Duration;

use arc_audio::{FRAME_SAMPLES, OpusDecoder, SAMPLE_RATE};
use crossbeam_channel::{Receiver, RecvTimeoutError, Sender};
use windows::Win32::Media::Audio::{
    AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
    IAudioClient, IAudioRenderClient, IMMDeviceEnumerator, MMDeviceEnumerator, WAVEFORMATEX,
};
use windows::Win32::System::Com::{CLSCTX_ALL, COINIT_MULTITHREADED, CoCreateInstance, CoInitializeEx};
use windows::core::HSTRING;

use crate::audio::id_of;

/// `WAVE_FORMAT_IEEE_FLOAT`.
const WAVE_FORMAT_IEEE_FLOAT: u16 = 3;
/// WASAPI buffer of 100 ms, in 100-nanosecond units.
const BUFFER_DURATION: i64 = 1_000_000;
/// Playback starts once 20 ms wait in the buffer, which absorbs some jitter.
const START_FRAMES: u32 = 2 * FRAME_SAMPLES as u32;
/// At most 60 ms wait in the buffer. Packets beyond it are dropped, which
/// keeps the delay down when the client's clock runs faster than the cable's.
const MAX_QUEUED_FRAMES: u32 = 6 * FRAME_SAMPLES as u32;
const POLL_INTERVAL: Duration = Duration::from_millis(5);
const RETRY_DELAY: Duration = Duration::from_secs(1);

/// A running playback. Dropping it stops the playback thread.
pub struct MicrophonePlayback {
    packets: Sender<Vec<u8>>,
    stop: Arc<AtomicBool>,
    thread: Option<JoinHandle<()>>,
}

impl MicrophonePlayback {
    /// Plays into the render endpoint with this ID.
    pub fn start(endpoint_id: String) -> MicrophonePlayback {
        let (packets, received) = crossbeam_channel::unbounded();
        let stop = Arc::new(AtomicBool::new(false));
        let flag = stop.clone();
        let thread = std::thread::Builder::new()
            .name("microphone".into())
            .spawn(move || run(endpoint_id, received, flag))
            .inspect_err(|error| tracing::warn!(%error, "microphone thread did not start"))
            .ok();
        MicrophonePlayback { packets, stop, thread }
    }

    /// Queues one Opus packet for playback.
    pub fn play(&self, packet: Vec<u8>) {
        let _ = self.packets.send(packet);
    }
}

impl Drop for MicrophonePlayback {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

fn run(endpoint_id: String, packets: Receiver<Vec<u8>>, stop: Arc<AtomicBool>) {
    if let Err(error) = unsafe { CoInitializeEx(None, COINIT_MULTITHREADED) }.ok() {
        tracing::warn!(%error, "COM did not start on the microphone thread");
        return;
    }
    let mut decoder = match OpusDecoder::new(1) {
        Ok(decoder) => decoder,
        Err(error) => {
            tracing::warn!(%error, "Opus decoder did not open");
            return;
        }
    };
    let enumerator: IMMDeviceEnumerator = match unsafe { CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_ALL) } {
        Ok(enumerator) => enumerator,
        Err(error) => {
            tracing::warn!(%error, "audio device enumerator unavailable");
            return;
        }
    };
    while !stop.load(Ordering::Relaxed) {
        if let Err(error) = play(&enumerator, &endpoint_id, &mut decoder, &packets, &stop) {
            tracing::warn!(%error, "microphone playback failed, retrying");
            std::thread::sleep(RETRY_DELAY);
            // Packets from the failed attempt are too old to play.
            while packets.try_recv().is_ok() {}
        }
    }
}

/// Plays packets until `stop` is set.
fn play(
    enumerator: &IMMDeviceEnumerator,
    endpoint_id: &str,
    decoder: &mut OpusDecoder,
    packets: &Receiver<Vec<u8>>,
    stop: &AtomicBool,
) -> windows::core::Result<()> {
    let device = unsafe { enumerator.GetDevice(&HSTRING::from(endpoint_id))? };
    let device_id = id_of(&device)?;
    let client: IAudioClient = unsafe { device.Activate(CLSCTX_ALL, None)? };
    let format = WAVEFORMATEX {
        wFormatTag: WAVE_FORMAT_IEEE_FLOAT,
        nChannels: 1,
        nSamplesPerSec: SAMPLE_RATE,
        nAvgBytesPerSec: SAMPLE_RATE * 4,
        nBlockAlign: 4,
        wBitsPerSample: 32,
        cbSize: 0,
    };
    let flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    unsafe { client.Initialize(AUDCLNT_SHAREMODE_SHARED, flags, BUFFER_DURATION, 0, &format, None)? };
    let limit = MAX_QUEUED_FRAMES.min(unsafe { client.GetBufferSize()? });
    let render: IAudioRenderClient = unsafe { client.GetService()? };
    tracing::info!(endpoint = %device_id, "microphone playback started");

    let mut started = false;
    let mut dropped = 0u64;
    while !stop.load(Ordering::Relaxed) {
        let packet = match packets.recv_timeout(POLL_INTERVAL) {
            Ok(packet) => packet,
            Err(RecvTimeoutError::Timeout) => continue,
            Err(RecvTimeoutError::Disconnected) => break,
        };
        let samples = match decoder.decode(&packet) {
            Ok(samples) => samples,
            Err(error) => {
                tracing::debug!(%error, "microphone packet not decoded");
                continue;
            }
        };
        let frames = samples.len() as u32;
        let queued = unsafe { client.GetCurrentPadding()? };
        if queued + frames > limit {
            dropped += 1;
            continue;
        }
        unsafe {
            let data = render.GetBuffer(frames)?;
            std::ptr::copy_nonoverlapping(samples.as_ptr(), data as *mut f32, samples.len());
            render.ReleaseBuffer(frames, 0)?;
        }
        if !started && queued + frames >= START_FRAMES {
            unsafe { client.Start()? };
            started = true;
        }
    }
    unsafe { client.Stop()? };
    tracing::info!(endpoint = %device_id, dropped, "microphone playback stopped");
    Ok(())
}
