// SPDX-License-Identifier: MPL-2.0

//! Host sound through WASAPI loopback, design document 13.
//!
//! The capture follows the default render endpoint unless the client chose
//! one, and reopens when the default changes. It asks WASAPI for 48 kHz
//! float in the most channels both the endpoint's mix and the client have,
//! stereo, 5.1, or 7.1, and WASAPI's channel matrix downmixes an endpoint
//! with more. The channels go into the Vorbis order of Opus mapping family 1,
//! and a multistream encoder makes 10 ms packets for the ring. A client that
//! reported its channels gets the layout as a ring record ahead of the first
//! packet in it.

use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use arc_audio::{SAMPLE_RATE, SurroundEncoder, host_sound_kbps};
use arc_ipc_win::ring::{FrameRecord, RecordKind};
use arc_proto::Message;
use arc_proto::v1::agent_event::Body as Event;
use arc_proto::v1::{AudioEndpoint, AudioEndpoints, AudioFormat, MicrophoneCable, StartAudio};
use windows::Win32::Devices::FunctionDiscovery::{PKEY_Device_FriendlyName, PKEY_DeviceInterface_FriendlyName};
use windows::Win32::Media::Audio::{
    AUDCLNT_BUFFERFLAGS_SILENT, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
    AUDCLNT_STREAMFLAGS_LOOPBACK, AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, DEVICE_STATE_ACTIVE, EDataFlow,
    IAudioCaptureClient, IAudioClient, IMMDevice, IMMDeviceEnumerator, MMDeviceEnumerator, WAVEFORMATEX,
    WAVEFORMATEXTENSIBLE, WAVEFORMATEXTENSIBLE_0, eCapture, eConsole, eRender,
};
use windows::Win32::Media::KernelStreaming::{
    SPEAKER_BACK_LEFT, SPEAKER_BACK_RIGHT, SPEAKER_FRONT_CENTER, SPEAKER_FRONT_LEFT, SPEAKER_FRONT_RIGHT,
    SPEAKER_LOW_FREQUENCY, SPEAKER_SIDE_LEFT, SPEAKER_SIDE_RIGHT, WAVE_FORMAT_EXTENSIBLE,
};
use windows::Win32::Media::Multimedia::KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
use windows::Win32::System::Com::{
    CLSCTX_ALL, COINIT_MULTITHREADED, CoCreateInstance, CoInitializeEx, CoTaskMemFree, STGM_READ,
};
use windows::core::HSTRING;

use crate::Shared;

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

/// Speaker groups of WAVEFORMATEXTENSIBLE channel masks. WASAPI interleaves
/// channels in the order of their mask bits.
const STEREO: u32 = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
const FRONT_AND_LFE: u32 = STEREO | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY;
const REAR_PAIR: u32 = SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
const SIDE_PAIR: u32 = SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;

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
    /// An empty endpoint ID in `start` captures the default render endpoint.
    pub fn start(shared: Arc<Shared>, start: StartAudio) -> AudioCapture {
        let stop = Arc::new(AtomicBool::new(false));
        let flag = stop.clone();
        let thread = std::thread::Builder::new()
            .name("audio".into())
            .spawn(move || run(shared, start, flag))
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

fn run(shared: Arc<Shared>, start: StartAudio, stop: Arc<AtomicBool>) {
    if let Err(error) = unsafe { CoInitializeEx(None, COINIT_MULTITHREADED) }.ok() {
        tracing::warn!(%error, "COM did not start on the audio thread");
        return;
    }
    let enumerator: IMMDeviceEnumerator = match unsafe { CoCreateInstance(&MMDeviceEnumerator, None, CLSCTX_ALL) } {
        Ok(enumerator) => enumerator,
        Err(error) => {
            tracing::warn!(%error, "audio device enumerator unavailable");
            return;
        }
    };
    while !stop.load(Ordering::Relaxed) {
        if let Err(error) = capture(&shared, &enumerator, &start, &stop) {
            tracing::warn!(%error, "audio capture failed, retrying");
            std::thread::sleep(RETRY_DELAY);
        }
    }
}

/// Captures until `stop` is set or the default endpoint changes. Each
/// capture chooses its layout anew, since another endpoint can have other
/// speakers.
fn capture(
    shared: &Shared,
    enumerator: &IMMDeviceEnumerator,
    start: &StartAudio,
    stop: &AtomicBool,
) -> anyhow::Result<()> {
    let follows_default = start.endpoint_id.is_empty();
    let device = if follows_default {
        unsafe { enumerator.GetDefaultAudioEndpoint(eRender, eConsole)? }
    } else {
        unsafe { enumerator.GetDevice(&HSTRING::from(&start.endpoint_id))? }
    };
    let device_id = id_of(&device)?;
    let client: IAudioClient = unsafe { device.Activate(CLSCTX_ALL, None)? };
    let mask = capture_mask(mix_channel_mask(&client)?, start.max_channels);
    let channels = mask.count_ones() as u16;
    let order = vorbis_order(channels);
    let mut encoder = SurroundEncoder::new(channels as u8, host_sound_kbps(channels.into(), start.high_quality))?;
    let block_align = channels * 4;
    let format = WAVEFORMATEXTENSIBLE {
        Format: WAVEFORMATEX {
            wFormatTag: WAVE_FORMAT_EXTENSIBLE as u16,
            nChannels: channels,
            nSamplesPerSec: SAMPLE_RATE,
            nAvgBytesPerSec: SAMPLE_RATE * block_align as u32,
            nBlockAlign: block_align,
            wBitsPerSample: 32,
            cbSize: (size_of::<WAVEFORMATEXTENSIBLE>() - size_of::<WAVEFORMATEX>()) as u16,
        },
        Samples: WAVEFORMATEXTENSIBLE_0 { wValidBitsPerSample: 32 },
        dwChannelMask: mask,
        SubFormat: KSDATAFORMAT_SUBTYPE_IEEE_FLOAT,
    };
    let flags =
        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    let format_pointer = (&format as *const WAVEFORMATEXTENSIBLE).cast::<WAVEFORMATEX>();
    unsafe { client.Initialize(AUDCLNT_SHAREMODE_SHARED, flags, BUFFER_DURATION, 0, format_pointer, None)? };
    let capture_client: IAudioCaptureClient = unsafe { client.GetService()? };
    unsafe { client.Start()? };
    tracing::info!(endpoint = %device_id, channels, "audio capture started");

    // Clients that did not report their channels know only stereo and get no layout.
    let layout = encoder.layout();
    let mut pending_format = (start.max_channels > 0).then(|| {
        AudioFormat {
            channels: layout.channels.into(),
            streams: layout.streams.into(),
            coupled_streams: layout.coupled_streams.into(),
            mapping: layout.mapping.clone(),
        }
        .encode_to_vec()
    });

    let mut last_default_check = Instant::now();
    while !stop.load(Ordering::Relaxed) {
        std::thread::sleep(POLL_INTERVAL);
        while unsafe { capture_client.GetNextPacketSize()? } > 0 {
            let mut data: *mut u8 = std::ptr::null_mut();
            let mut frames = 0u32;
            let mut buffer_flags = 0u32;
            unsafe { capture_client.GetBuffer(&mut data, &mut frames, &mut buffer_flags, None, None)? };
            let capture_us = arc_ipc_win::clock::now_micros();
            let samples = frames as usize * channels as usize;
            let silent = buffer_flags & AUDCLNT_BUFFERFLAGS_SILENT.0 as u32 != 0;
            let chunk: Vec<f32> = if silent || data.is_null() {
                vec![0.0; samples]
            } else {
                let captured = unsafe { std::slice::from_raw_parts(data as *const f32, samples) };
                captured
                    .chunks_exact(channels as usize)
                    .flat_map(|frame| order.iter().map(|&source| frame[source]))
                    .collect()
            };
            unsafe { capture_client.ReleaseBuffer(frames)? };
            send_packets(shared, &mut encoder, &mut pending_format, &chunk, capture_us);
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

/// The speakers of the endpoint's mix, none for a mix without a channel mask.
fn mix_channel_mask(client: &IAudioClient) -> windows::core::Result<u32> {
    unsafe {
        let mix = client.GetMixFormat()?;
        let mask = if (*mix).wFormatTag == WAVE_FORMAT_EXTENSIBLE as u16 {
            (*mix.cast::<WAVEFORMATEXTENSIBLE>()).dwChannelMask
        } else {
            0
        };
        CoTaskMemFree(Some(mix as *const _));
        Ok(mask)
    }
}

/// The channel mask to capture, 7.1, 5.1 with the rear or the side pair, or
/// stereo, as far as both the mix and the client have the speakers.
fn capture_mask(mix_mask: u32, max_channels: u32) -> u32 {
    let mix_has = |speakers: u32| mix_mask & speakers == speakers;
    if max_channels >= 8 && mix_has(FRONT_AND_LFE | REAR_PAIR | SIDE_PAIR) {
        FRONT_AND_LFE | REAR_PAIR | SIDE_PAIR
    } else if max_channels >= 6 && mix_has(FRONT_AND_LFE | REAR_PAIR) {
        FRONT_AND_LFE | REAR_PAIR
    } else if max_channels >= 6 && mix_has(FRONT_AND_LFE | SIDE_PAIR) {
        FRONT_AND_LFE | SIDE_PAIR
    } else {
        STEREO
    }
}

/// For each channel in Vorbis order, its position in WASAPI's order. WASAPI
/// gives front left, front right, center, LFE, then the rear pair and the
/// side pair. Vorbis order puts center between the front pair, the side
/// pair of 7.1 before the rear pair, and LFE last.
fn vorbis_order(channels: u16) -> &'static [usize] {
    match channels {
        8 => &[0, 2, 1, 6, 7, 4, 5, 3],
        6 => &[0, 2, 1, 4, 5, 3],
        _ => &[0, 1],
    }
}

/// Encodes the samples and writes the packets to the ring, after the layout
/// while it is still pending.
fn send_packets(
    shared: &Shared,
    encoder: &mut SurroundEncoder,
    pending_format: &mut Option<Vec<u8>>,
    samples: &[f32],
    capture_us: u64,
) {
    let packets = match encoder.push(samples) {
        Ok(packets) => packets,
        Err(error) => {
            tracing::warn!(%error, "Opus encoding failed");
            return;
        }
    };
    let mut ring = shared.ring.lock().expect("ring lock");
    if let Some(format) = pending_format.take() {
        let record = FrameRecord {
            kind: RecordKind::AudioFormat,
            display: 0,
            keyframe: false,
            codec: 0,
            capture_us,
            encode_start_us: capture_us,
            encode_end_us: capture_us,
            data: format,
        };
        // A full ring keeps the layout pending and drops the packets in it.
        if ring.push(&record).is_err() {
            *pending_format = Some(record.data);
            return;
        }
    }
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
        let _ = ring.push(&record);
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
