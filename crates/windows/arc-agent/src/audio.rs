// SPDX-License-Identifier: MPL-2.0

//! Host sound through WASAPI loopback, design document 13.
//!
//! The capture follows the default render endpoint unless the client chose
//! one, and reopens when the default changes. Windows converts the mix to
//! 48 kHz float stereo, which Opus encodes in 10 ms packets for the ring.

use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use arc_audio::{HOST_SOUND_KBPS, OpusEncoder, SAMPLE_RATE};
use arc_ipc_win::ring::{FrameRecord, RecordKind};
use arc_proto::v1::agent_event::Body as Event;
use arc_proto::v1::{AudioEndpoint, AudioEndpoints, MicrophoneCable};
use windows::Win32::Devices::FunctionDiscovery::{PKEY_Device_FriendlyName, PKEY_DeviceInterface_FriendlyName};
use windows::Win32::Media::Audio::{
    AUDCLNT_BUFFERFLAGS_SILENT, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
    AUDCLNT_STREAMFLAGS_LOOPBACK, AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, DEVICE_STATE_ACTIVE, EDataFlow,
    IAudioCaptureClient, IAudioClient, IMMDevice, IMMDeviceEnumerator, MMDeviceEnumerator, WAVEFORMATEX, eCapture,
    eConsole, eRender,
};
use windows::Win32::System::Com::{
    CLSCTX_ALL, COINIT_MULTITHREADED, CoCreateInstance, CoInitializeEx, CoTaskMemFree, STGM_READ,
};
use windows::core::HSTRING;

use crate::Shared;

const CHANNELS: u16 = 2;
/// `WAVE_FORMAT_IEEE_FLOAT`.
const WAVE_FORMAT_IEEE_FLOAT: u16 = 3;
/// WASAPI buffer of 20 ms, in 100-nanosecond units.
const BUFFER_DURATION: i64 = 200_000;
const POLL_INTERVAL: Duration = Duration::from_millis(5);
const DEFAULT_CHECK_INTERVAL: Duration = Duration::from_secs(1);
const RETRY_DELAY: Duration = Duration::from_secs(1);
/// How often the agent looks for added, removed, or renamed render endpoints.
const ENDPOINT_CHECK_INTERVAL: Duration = Duration::from_secs(2);
/// Device interface names of virtual audio cables for the client
/// microphone. VB-CABLE calls its interface "VB-Audio Virtual Cable", and its
/// A+B and C+D packs "VB-Audio Cable A" and so on.
const CABLE_INTERFACE_PREFIXES: [&str; 2] = ["VB-Audio Virtual Cable", "VB-Audio Cable "];

/// Reports the active render endpoints and the microphone cable to the
/// service once, and again whenever they change, so clients can offer them.
pub fn watch_endpoints(shared: Arc<Shared>) -> std::io::Result<()> {
    std::thread::Builder::new().name("audio-endpoints".into()).spawn(move || {
        if let Err(error) = unsafe { CoInitializeEx(None, COINIT_MULTITHREADED) }.ok() {
            tracing::warn!(%error, "COM did not start on the endpoint thread");
            return;
        }
        let enumerator: IMMDeviceEnumerator = match unsafe { CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_ALL) } {
            Ok(enumerator) => enumerator,
            Err(error) => {
                tracing::warn!(%error, "audio device enumerator unavailable, so clients get no endpoint list");
                return;
            }
        };
        let mut reported: Option<AudioEndpoints> = None;
        loop {
            match audio_endpoints(&enumerator, shared.microphone_endpoint.as_deref()) {
                Ok(endpoints) if reported.as_ref() != Some(&endpoints) => {
                    shared.events.send(Event::AudioEndpoints(endpoints.clone()));
                    reported = Some(endpoints);
                }
                Ok(_) => {}
                Err(error) => tracing::debug!(%error, "render endpoints could not be listed"),
            }
            std::thread::sleep(ENDPOINT_CHECK_INTERVAL);
        }
    })?;
    Ok(())
}

/// An active endpoint with its name and the name of its device interface,
/// which both sides of a virtual cable share.
struct NamedEndpoint {
    id: String,
    name: String,
    interface: String,
}

/// The active render endpoints with their friendly names, and the cable for
/// the microphone. That is the endpoint from the host settings when they
/// name one, or else the first known cable whose render and capture sides
/// are both active. The cable's render side is left out of the endpoints, so
/// clients never hear their own microphone. A host without any endpoint has
/// no default either.
fn audio_endpoints(
    enumerator: &IMMDeviceEnumerator,
    configured: Option<&str>,
) -> windows::core::Result<AudioEndpoints> {
    let default_id =
        unsafe { enumerator.GetDefaultAudioEndpoint(eRender, eConsole) }.and_then(|device| id_of(&device)).ok();
    let captures = named_endpoints(enumerator, eCapture)?;
    let mut endpoints = Vec::new();
    let mut microphone_cable = None;
    for render in named_endpoints(enumerator, eRender)? {
        let capture_name =
            captures.iter().find(|capture| capture.interface == render.interface).map(|capture| capture.name.clone());
        let is_cable = match configured {
            Some(id) => render.id == id,
            None => {
                capture_name.is_some()
                    && CABLE_INTERFACE_PREFIXES.iter().any(|prefix| render.interface.starts_with(prefix))
            }
        };
        if is_cable && microphone_cable.is_none() {
            microphone_cable = Some(MicrophoneCable {
                render_id: render.id,
                render_name: render.name,
                capture_name: capture_name.unwrap_or_default(),
            });
        } else {
            endpoints.push(AudioEndpoint {
                is_default: default_id.as_deref() == Some(render.id.as_str()),
                id: render.id,
                name: render.name,
            });
        }
    }
    Ok(AudioEndpoints { endpoints, microphone_cable })
}

fn named_endpoints(enumerator: &IMMDeviceEnumerator, flow: EDataFlow) -> windows::core::Result<Vec<NamedEndpoint>> {
    let collection = unsafe { enumerator.EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE)? };
    let count = unsafe { collection.GetCount()? };
    (0..count)
        .map(|index| {
            let device = unsafe { collection.Item(index)? };
            let properties = unsafe { device.OpenPropertyStore(STGM_READ)? };
            Ok(NamedEndpoint {
                id: id_of(&device)?,
                name: unsafe { properties.GetValue(&PKEY_Device_FriendlyName)? }.to_string(),
                interface: unsafe { properties.GetValue(&PKEY_DeviceInterface_FriendlyName)? }.to_string(),
            })
        })
        .collect()
}

/// A running capture. Dropping it stops the capture thread.
pub struct AudioCapture {
    stop: Arc<AtomicBool>,
    thread: Option<JoinHandle<()>>,
}

impl AudioCapture {
    /// `endpoint_id` is empty for the default render endpoint.
    pub fn start(shared: Arc<Shared>, endpoint_id: String, bitrate_kbps: u32) -> AudioCapture {
        let stop = Arc::new(AtomicBool::new(false));
        let flag = stop.clone();
        let thread = std::thread::Builder::new()
            .name("audio".into())
            .spawn(move || run(shared, endpoint_id, bitrate_kbps, flag))
            .inspect_err(|error| tracing::warn!(%error, "audio thread did not start"))
            .ok();
        AudioCapture { stop, thread }
    }
}

impl Drop for AudioCapture {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

fn run(shared: Arc<Shared>, endpoint_id: String, bitrate_kbps: u32, stop: Arc<AtomicBool>) {
    if let Err(error) = unsafe { CoInitializeEx(None, COINIT_MULTITHREADED) }.ok() {
        tracing::warn!(%error, "COM did not start on the audio thread");
        return;
    }
    let bitrate = if bitrate_kbps == 0 { HOST_SOUND_KBPS } else { bitrate_kbps };
    let mut encoder = match OpusEncoder::new(CHANNELS, bitrate) {
        Ok(encoder) => encoder,
        Err(error) => {
            tracing::warn!(%error, "Opus encoder did not open");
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
        if let Err(error) = capture(&shared, &enumerator, &endpoint_id, &mut encoder, &stop) {
            tracing::warn!(%error, "audio capture failed, retrying");
            std::thread::sleep(RETRY_DELAY);
        }
    }
}

/// Captures until `stop` is set or the default endpoint changes.
fn capture(
    shared: &Shared,
    enumerator: &IMMDeviceEnumerator,
    endpoint_id: &str,
    encoder: &mut OpusEncoder,
    stop: &AtomicBool,
) -> windows::core::Result<()> {
    let follows_default = endpoint_id.is_empty();
    let device = if follows_default {
        unsafe { enumerator.GetDefaultAudioEndpoint(eRender, eConsole)? }
    } else {
        unsafe { enumerator.GetDevice(&HSTRING::from(endpoint_id))? }
    };
    let device_id = id_of(&device)?;
    let client: IAudioClient = unsafe { device.Activate(CLSCTX_ALL, None)? };
    let block_align = CHANNELS * 4;
    let format = WAVEFORMATEX {
        wFormatTag: WAVE_FORMAT_IEEE_FLOAT,
        nChannels: CHANNELS,
        nSamplesPerSec: SAMPLE_RATE,
        nAvgBytesPerSec: SAMPLE_RATE * block_align as u32,
        nBlockAlign: block_align,
        wBitsPerSample: 32,
        cbSize: 0,
    };
    let flags =
        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    unsafe { client.Initialize(AUDCLNT_SHAREMODE_SHARED, flags, BUFFER_DURATION, 0, &format, None)? };
    let capture_client: IAudioCaptureClient = unsafe { client.GetService()? };
    unsafe { client.Start()? };
    tracing::info!(endpoint = %device_id, "audio capture started");

    let mut last_default_check = Instant::now();
    while !stop.load(Ordering::Relaxed) {
        std::thread::sleep(POLL_INTERVAL);
        while unsafe { capture_client.GetNextPacketSize()? } > 0 {
            let mut data: *mut u8 = std::ptr::null_mut();
            let mut frames = 0u32;
            let mut buffer_flags = 0u32;
            unsafe { capture_client.GetBuffer(&mut data, &mut frames, &mut buffer_flags, None, None)? };
            let capture_us = arc_ipc_win::clock::now_micros();
            let samples = frames as usize * CHANNELS as usize;
            let silent = buffer_flags & AUDCLNT_BUFFERFLAGS_SILENT.0 as u32 != 0;
            let chunk: Vec<f32> = if silent || data.is_null() {
                vec![0.0; samples]
            } else {
                unsafe { std::slice::from_raw_parts(data as *const f32, samples).to_vec() }
            };
            unsafe { capture_client.ReleaseBuffer(frames)? };
            send_packets(shared, encoder, &chunk, capture_us);
        }
        if follows_default && last_default_check.elapsed() >= DEFAULT_CHECK_INTERVAL {
            last_default_check = Instant::now();
            let current =
                unsafe { enumerator.GetDefaultAudioEndpoint(eRender, eConsole) }.and_then(|device| id_of(&device));
            if current.is_ok_and(|current| current != device_id) {
                tracing::info!("default audio endpoint changed");
                break;
            }
        }
    }
    unsafe { client.Stop()? };
    Ok(())
}

fn send_packets(shared: &Shared, encoder: &mut OpusEncoder, samples: &[f32], capture_us: u64) {
    let packets = match encoder.push(samples) {
        Ok(packets) => packets,
        Err(error) => {
            tracing::warn!(%error, "Opus encoding failed");
            return;
        }
    };
    for data in packets {
        let record = FrameRecord {
            kind: RecordKind::Audio,
            display: 0,
            keyframe: false,
            codec: 0,
            capture_us,
            encode_start_us: capture_us,
            encode_end_us: arc_ipc_win::clock::now_micros(),
            data,
        };
        // A full ring drops this packet. Opus conceals a lost packet on the client.
        let _ = shared.ring.lock().expect("ring lock").push(&record);
    }
}

pub(crate) fn id_of(device: &IMMDevice) -> windows::core::Result<String> {
    unsafe {
        let id = device.GetId()?;
        let text = id.to_string().unwrap_or_default();
        CoTaskMemFree(Some(id.0 as *const _));
        Ok(text)
    }
}
