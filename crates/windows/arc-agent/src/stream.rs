// SPDX-License-Identifier: MPL-2.0

//! Capture and encode loop of one streamed display, design document 04.
//!
//! Each display runs on its own thread with its own D3D11 device on the
//! adapter that owns the output. The thread keeps the newest captured frame
//! until the frame rate limit, the quality preference and the service's send
//! budget let it through, so a paused or limited stream always encodes the
//! latest picture.
//!
//! Once the screen stops changing, the thread encodes the last picture again
//! as one refinement frame, so text turns sharp. A keyframe request while the
//! screen stays unchanged encodes the last picture as a keyframe right away.

use std::collections::VecDeque;
use std::sync::Arc;
use std::sync::atomic::Ordering;
use std::thread::JoinHandle;
use std::time::{Duration, Instant};

use arc_capture_dxgi::pointer::CursorImage;
use arc_capture_dxgi::{CaptureError, Captured, Duplicator, PointerPosition, desktop};
use arc_encode_win::{Candidate, EncodeError, EncoderSettings, FrameKind, VideoEncoder};
use arc_ipc_win::IpcError;
use arc_ipc_win::ring::{FrameRecord, RecordKind};
use arc_proto::v1::agent_event::Body as Event;
use arc_proto::v1::cursor_message::Body as CursorBody;
use arc_proto::v1::{
    ChromaFormat, Codec, CursorMessage, CursorPosition, CursorShape, EncoderStatistics, ErrorCode, QualityPreference,
    StreamStarted, StreamTarget,
};
use arc_stats::RollingWindow;
use crossbeam_channel::{Receiver, RecvTimeoutError, Sender, TryRecvError};
use windows::Win32::Graphics::Direct3D11::ID3D11Texture2D;

use crate::Shared;

const REPORT_INTERVAL: Duration = Duration::from_secs(1);
const CAPTURE_WAIT_MS: u32 = 100;
const REOPEN_DELAY: Duration = Duration::from_secs(1);
/// How long an output may stay missing before its stream ends. Outputs
/// disappear briefly during mode changes.
const OUTPUT_GONE_AFTER: Duration = Duration::from_secs(5);
/// Time without a new frame before the refinement frame.
const REFINEMENT_DELAY: Duration = Duration::from_millis(250);
/// Cursor shapes the client keeps, design document 11.
const CLIENT_SHAPE_CACHE: usize = 64;
/// Encode times kept for the statistics.
const ENCODE_WINDOW: usize = 240;

pub enum StreamCommand {
    Bitrate(u32),
    Keyframe,
    Pause(bool),
    FrameRateLimit(u32),
    Quality(QualityPreference),
    Stop,
}

pub struct StreamHandle {
    commands: Sender<StreamCommand>,
    thread: JoinHandle<()>,
}

impl StreamHandle {
    pub fn start(
        shared: Arc<Shared>,
        target: StreamTarget,
        encoder: &arc_proto::v1::EncoderSettings,
        refresh_mhz: u32,
        scale_percent: u32,
    ) -> std::io::Result<StreamHandle> {
        let (commands, receiver) = crossbeam_channel::unbounded();
        let stream = Stream {
            shared,
            codec: Codec::try_from(encoder.codec).unwrap_or(Codec::H264),
            bit_depth: encoder.bit_depth,
            chroma: ChromaFormat::try_from(encoder.chroma).unwrap_or(ChromaFormat::ChromaFormat420),
            hdr: false,
            bitrate_kbps: encoder.bitrate_kbps,
            frame_rate_limit: encoder.frame_rate_limit,
            quality: QualityPreference::try_from(encoder.quality).unwrap_or(QualityPreference::Balanced),
            refresh_mhz,
            scale_percent,
            pixels: 0,
            opened_frame_rate: 0,
            paused: false,
            force_keyframe: true,
            last_encode: None,
            next_frame_due: None,
            sent_shapes: VecDeque::new(),
            encode_us: RollingWindow::new(ENCODE_WINDOW),
            frames: 0,
            last_report: Instant::now(),
            encoder_name: String::new(),
            target,
        };
        let thread = std::thread::Builder::new()
            .name(format!("stream-{}", stream.target.display))
            .spawn(move || stream.run(receiver))?;
        Ok(StreamHandle { commands, thread })
    }

    pub fn send(&self, command: StreamCommand) {
        let _ = self.commands.send(command);
    }

    pub fn stop(self) {
        let _ = self.commands.send(StreamCommand::Stop);
        let _ = self.thread.join();
    }
}

struct Stream {
    shared: Arc<Shared>,
    target: StreamTarget,
    codec: Codec,
    /// 8 or 10.
    bit_depth: u32,
    chroma: ChromaFormat,
    /// The open capture delivers HDR frames, which a 10-bit stream asks for.
    hdr: bool,
    bitrate_kbps: u32,
    /// 0 follows the display's refresh rate.
    frame_rate_limit: u32,
    quality: QualityPreference,
    refresh_mhz: u32,
    scale_percent: u32,
    /// Pixels of the captured output, set when an encoder opens.
    pixels: u64,
    /// The frame rate the encoder opened with, which its rate control spreads
    /// the bitrate over.
    opened_frame_rate: u32,
    /// The service's send budget ran out.
    paused: bool,
    force_keyframe: bool,
    last_encode: Option<Instant>,
    /// When the frame rate limit admits the next new frame. Due times follow
    /// a fixed grid, so a frame that goes out late does not delay the ones
    /// after it.
    next_frame_due: Option<Instant>,
    /// Hashes of shapes the client has, oldest first.
    sent_shapes: VecDeque<u64>,
    encode_us: RollingWindow,
    frames: u32,
    last_report: Instant,
    encoder_name: String,
}

/// Frames of one capture session.
#[derive(Default)]
struct Frames {
    /// The newest captured frame that the encoder has not seen, with its capture time.
    pending: Option<(ID3D11Texture2D, u64)>,
    /// The last encoded picture, which stays on screen until a new frame arrives.
    shown: Option<ID3D11Texture2D>,
    /// The shown picture went out as a refinement frame.
    refined: bool,
}

impl Stream {
    fn run(mut self, commands: Receiver<StreamCommand>) {
        if let Err(error) = desktop::attach_to_input_desktop() {
            tracing::warn!(%error, "capture thread could not attach to the input desktop");
        }
        let display_id = self.target.display;
        let mut candidate_index = 0;
        let mut output_missing_since: Option<Instant> = None;
        loop {
            let duplicator = match Duplicator::open(&self.target.device_name, self.bit_depth > 8) {
                Ok(duplicator) => {
                    output_missing_since = None;
                    duplicator
                }
                Err(error) => {
                    if matches!(error, CaptureError::NoOutput(_))
                        && output_missing_since.get_or_insert_with(Instant::now).elapsed() >= OUTPUT_GONE_AFTER
                    {
                        self.shared.events.error(
                            ErrorCode::DisplayUnavailable,
                            display_id,
                            "the display was removed while streaming",
                        );
                        return;
                    }
                    tracing::warn!(%error, display = display_id, "desktop duplication did not open");
                    if self.wait_for_commands(&commands, REOPEN_DELAY) {
                        return;
                    }
                    let _ = desktop::attach_to_input_desktop();
                    continue;
                }
            };
            let candidates: Vec<Candidate> =
                arc_encode_win::probe(duplicator.adapter_luid(), self.shared.openh264.as_deref())
                    .into_iter()
                    .filter(|candidate| {
                        candidate.codec == self.codec
                            && candidate.bit_depth == self.bit_depth
                            && candidate.chroma == self.chroma
                    })
                    .collect();
            let Some((encoder, index)) = self.open_encoder(&duplicator, &candidates, candidate_index) else {
                self.shared.events.error(
                    ErrorCode::EncoderFailed,
                    display_id,
                    format!("no {:?} encoder with {} bits and {:?} opened", self.codec, self.bit_depth, self.chroma),
                );
                return;
            };
            candidate_index = index;
            if self.capture(duplicator, encoder, &candidates, &mut candidate_index, &commands) {
                return;
            }
            // Desktop Duplication lost access after a desktop switch or a mode
            // change, so the thread follows the input desktop and opens the output again.
            match desktop::attach_to_input_desktop() {
                Ok(info) => tracing::info!(desktop = %info.name, display = display_id, "capture re-attached"),
                Err(error) => tracing::warn!(%error, display = display_id, "re-attaching to the input desktop failed"),
            }
        }
    }

    /// Captures and encodes until access is lost. Returns true when the stream stops.
    fn capture(
        &mut self,
        mut duplicator: Duplicator,
        mut encoder: Box<dyn VideoEncoder>,
        candidates: &[Candidate],
        candidate_index: &mut usize,
        commands: &Receiver<StreamCommand>,
    ) -> bool {
        self.announce(encoder.as_ref());
        self.force_keyframe = true;
        let mut frames = Frames::default();
        loop {
            if !self.apply_commands(commands, encoder.as_mut()) {
                return true;
            }
            match duplicator.next_frame(self.wait_ms(frames.pending.is_some())) {
                Ok(Some(captured)) => {
                    if let Some(frame) = self.on_captured(captured, duplicator.size()) {
                        frames.pending = Some(frame);
                    }
                }
                Ok(None) => {}
                Err(CaptureError::AccessLost) => return false,
                Err(error) => {
                    tracing::warn!(%error, display = self.target.display, "capture failed");
                    return false;
                }
            }
            if let Some((texture, capture_us, kind)) = self.next_job(&mut frames) {
                if let Err(error) = self.encode(encoder.as_mut(), &texture, capture_us, kind) {
                    tracing::warn!(%error, encoder = encoder.name(), "encoder failed, trying the next one");
                    let Some((next, index)) = self.open_encoder(&duplicator, candidates, *candidate_index + 1) else {
                        self.shared.events.error(ErrorCode::EncoderFailed, self.target.display, format!("{error}"));
                        return true;
                    };
                    encoder = next;
                    *candidate_index = index;
                    self.announce(encoder.as_ref());
                    self.force_keyframe = true;
                }
            }
            self.report();
        }
    }

    fn open_encoder(
        &mut self,
        duplicator: &Duplicator,
        candidates: &[Candidate],
        start: usize,
    ) -> Option<(Box<dyn VideoEncoder>, usize)> {
        let (width, height) = duplicator.size();
        self.pixels = width as u64 * height as u64;
        self.opened_frame_rate = self.encoder_frame_rate();
        self.hdr = duplicator.hdr();
        let settings = EncoderSettings {
            width,
            height,
            frame_rate: self.opened_frame_rate,
            bitrate_kbps: self.encoder_bitrate(),
            bit_depth: self.bit_depth,
            chroma: self.chroma,
            hdr: self.hdr,
        };
        for (index, candidate) in candidates.iter().enumerate().skip(start) {
            match arc_encode_win::open(
                candidate,
                duplicator.adapter_luid(),
                duplicator.device(),
                duplicator.context(),
                &settings,
            ) {
                Ok(encoder) => return Some((encoder, index)),
                Err(error) => tracing::warn!(%error, encoder = %candidate.name, "encoder did not open"),
            }
        }
        None
    }

    fn refresh_hz(&self) -> u32 {
        match (self.refresh_mhz + 500) / 1000 {
            0 => 60,
            hz => hz,
        }
    }

    fn encoder_frame_rate(&self) -> u32 {
        match self.frame_rate_limit {
            0 => self.refresh_hz(),
            limit => limit.min(self.refresh_hz()),
        }
    }

    fn frame_interval(&self) -> Option<Duration> {
        let rate = self.paced_frame_rate();
        (self.frame_rate_limit > 0 || rate < self.encoder_frame_rate())
            .then(|| Duration::from_micros(1_000_000 / rate as u64))
    }

    /// The frame rate after the frame rate limit and the quality preference.
    fn paced_frame_rate(&self) -> u32 {
        quality_frame_rate(self.quality, self.bitrate_kbps, self.pixels, self.encoder_frame_rate())
    }

    /// The rate for the encoder. Its rate control gives each frame the
    /// bitrate divided by the frame rate it opened with, so a stream paced
    /// below that rate asks for proportionally more, and each paced frame
    /// gets its share of the target bitrate.
    fn encoder_bitrate(&self) -> u32 {
        (self.bitrate_kbps as u64 * self.opened_frame_rate as u64 / self.paced_frame_rate() as u64) as u32
    }

    fn apply_encoder_bitrate(&self, encoder: &mut dyn VideoEncoder) {
        let kbps = self.encoder_bitrate();
        if let Err(error) = encoder.set_bitrate(kbps) {
            tracing::warn!(%error, kbps, "bitrate change failed");
        }
    }

    /// The frame the encoder takes next and how it codes it. Nothing goes to
    /// the encoder while capture is paused. A pending frame waits for the
    /// frame rate limit. Without one, a keyframe request or the refinement
    /// encodes the shown picture again, stamped with the current time.
    fn next_job(&mut self, frames: &mut Frames) -> Option<(ID3D11Texture2D, u64, FrameKind)> {
        if self.paused {
            return None;
        }
        if frames.pending.is_some() {
            if let Some(interval) = self.frame_interval() {
                let now = Instant::now();
                let due = self.next_frame_due.unwrap_or(now);
                if now < due {
                    return None;
                }
                // A frame more than one interval late, after a still screen, starts a new grid.
                self.next_frame_due = Some(if now - due >= interval { now + interval } else { due + interval });
            }
            let (texture, capture_us) = frames.pending.take().expect("a frame is pending");
            frames.shown = Some(texture.clone());
            frames.refined = false;
            return Some((texture, capture_us, self.take_keyframe_request()));
        }
        let shown = frames.shown.clone()?;
        let now_us = arc_ipc_win::clock::now_micros();
        if self.force_keyframe {
            frames.refined = false;
            return Some((shown, now_us, self.take_keyframe_request()));
        }
        let quiet = self.last_encode.is_some_and(|last| last.elapsed() >= REFINEMENT_DELAY);
        if quiet && !frames.refined {
            frames.refined = true;
            return Some((shown, now_us, FrameKind::Refinement));
        }
        None
    }

    fn take_keyframe_request(&mut self) -> FrameKind {
        if std::mem::take(&mut self.force_keyframe) { FrameKind::Keyframe } else { FrameKind::Regular }
    }

    /// Waits for the next captured frame, or only until the frame rate limit
    /// lets a held frame through, rounded up to whole milliseconds.
    fn wait_ms(&self, has_pending: bool) -> u32 {
        match (has_pending && !self.paused, self.next_frame_due) {
            (true, Some(due)) => {
                let remaining = due.saturating_duration_since(Instant::now());
                (remaining.as_micros().div_ceil(1000) as u32).clamp(1, CAPTURE_WAIT_MS)
            }
            _ => CAPTURE_WAIT_MS,
        }
    }

    /// Applies queued commands. Returns false when the stream stops.
    fn apply_commands(&mut self, commands: &Receiver<StreamCommand>, encoder: &mut dyn VideoEncoder) -> bool {
        loop {
            match commands.try_recv() {
                Ok(StreamCommand::Stop) | Err(TryRecvError::Disconnected) => return false,
                Ok(command) => {
                    let changes_rate = matches!(
                        command,
                        StreamCommand::Bitrate(_) | StreamCommand::FrameRateLimit(_) | StreamCommand::Quality(_)
                    );
                    self.store(command);
                    if changes_rate {
                        self.apply_encoder_bitrate(encoder);
                    }
                }
                Err(TryRecvError::Empty) => return true,
            }
        }
    }

    /// Waits while no output is open. Returns true when the stream stops.
    fn wait_for_commands(&mut self, commands: &Receiver<StreamCommand>, delay: Duration) -> bool {
        match commands.recv_timeout(delay) {
            Ok(StreamCommand::Stop) | Err(RecvTimeoutError::Disconnected) => true,
            Ok(other) => {
                self.store(other);
                false
            }
            Err(RecvTimeoutError::Timeout) => false,
        }
    }

    fn store(&mut self, command: StreamCommand) {
        match command {
            StreamCommand::Bitrate(kbps) => self.bitrate_kbps = kbps,
            StreamCommand::Keyframe => self.force_keyframe = true,
            StreamCommand::Pause(paused) => self.paused = paused,
            StreamCommand::FrameRateLimit(limit) => {
                self.frame_rate_limit = limit;
                self.next_frame_due = None;
            }
            StreamCommand::Quality(quality) => self.quality = quality,
            StreamCommand::Stop => {}
        }
    }

    fn announce(&mut self, encoder: &dyn VideoEncoder) {
        let (width, height) = encoder.size();
        self.encoder_name = encoder.name().to_string();
        tracing::info!(
            display = self.target.display,
            width,
            height,
            bit_depth = self.bit_depth,
            chroma = ?self.chroma,
            hdr = self.hdr,
            encoder = %self.encoder_name,
            "stream started"
        );
        self.shared.events.send(Event::StreamStarted(StreamStarted {
            display: self.target.display,
            codec: encoder.codec() as i32,
            width_px: width,
            height_px: height,
            refresh_mhz: self.refresh_mhz,
            encoder_name: self.encoder_name.clone(),
            chroma: self.chroma as i32,
            bit_depth: self.bit_depth,
            hdr: self.hdr,
        }));
    }

    /// Sends cursor updates and returns the new frame, when the image changed.
    fn on_captured(&mut self, captured: Captured, size: (u32, u32)) -> Option<(ID3D11Texture2D, u64)> {
        if let Some(shape) = captured.pointer_shape {
            self.send_shape(shape);
        }
        if let Some(position) = captured.pointer_position {
            self.send_position(position, size);
        }
        captured.texture.map(|texture| (texture, captured.capture_us))
    }

    /// Sends a shape's pixels the first time and its hash while the client still has it.
    fn send_shape(&mut self, shape: CursorImage) {
        let body = if self.sent_shapes.contains(&shape.hash) {
            CursorBody::ShapeHash(shape.hash)
        } else {
            if self.sent_shapes.len() == CLIENT_SHAPE_CACHE {
                self.sent_shapes.pop_front();
            }
            self.sent_shapes.push_back(shape.hash);
            CursorBody::Shape(CursorShape {
                hash: shape.hash,
                width: shape.width,
                height: shape.height,
                hotspot_x: shape.hotspot_x,
                hotspot_y: shape.hotspot_y,
                argb: shape.argb,
                inversion_mask: shape.inversion_mask,
                scale_percent: self.scale_percent,
            })
        };
        self.shared.events.send(Event::Cursor(CursorMessage { body: Some(body) }));
    }

    fn send_position(&self, position: PointerPosition, (width, height): (u32, u32)) {
        let scale = |value: i32, extent: u32| {
            let last = extent.max(2) - 1;
            (value.clamp(0, last as i32) as u64 * 65535 / last as u64) as u32
        };
        self.shared.events.send(Event::CursorPosition(CursorPosition {
            display: self.target.display,
            x: scale(position.x, width),
            y: scale(position.y, height),
            visible: position.visible,
            suppressed: self.shared.cursor_suppressed.load(Ordering::Relaxed),
            last_pointer_sequence: self.shared.last_pointer_sequence.load(Ordering::Relaxed),
        }));
    }

    fn encode(
        &mut self,
        encoder: &mut dyn VideoEncoder,
        texture: &ID3D11Texture2D,
        capture_us: u64,
        kind: FrameKind,
    ) -> Result<(), EncodeError> {
        self.last_encode = Some(Instant::now());
        let frames = encoder.encode(texture, capture_us, kind)?;
        for frame in frames {
            self.encode_us.push(frame.encode_end_us.saturating_sub(frame.encode_start_us));
            self.frames += 1;
            let record = FrameRecord {
                kind: RecordKind::Video,
                display: self.target.display as u8,
                keyframe: frame.keyframe,
                codec: encoder.codec() as i32 as u8,
                capture_us: frame.capture_us,
                encode_start_us: frame.encode_start_us,
                encode_end_us: frame.encode_end_us,
                data: frame.data,
            };
            let pushed = self.shared.ring.lock().expect("ring lock").push(&record);
            match pushed {
                Ok(()) => {}
                Err(IpcError::Full(_) | IpcError::TooLarge(_)) => {
                    // The client misses this frame, so the next one must not refer to it.
                    self.shared.events.send(Event::FrameDropped(self.target.display));
                    self.force_keyframe = true;
                }
                Err(error) => tracing::warn!(%error, "frame ring write failed"),
            }
        }
        Ok(())
    }

    fn report(&mut self) {
        if self.last_report.elapsed() < REPORT_INTERVAL {
            return;
        }
        let percentiles = self.encode_us.percentiles();
        self.shared.events.send(Event::EncoderStatistics(EncoderStatistics {
            display: self.target.display,
            frames: std::mem::take(&mut self.frames),
            encode_p50_us: percentiles.p50 as u32,
            encode_p95_us: percentiles.p95 as u32,
            encoder_name: self.encoder_name.clone(),
        }));
        self.last_report = Instant::now();
    }
}

/// The frame rate the quality preference allows at this bitrate, design
/// document 13. Smoothness keeps the full rate. Balanced and Sharpness lower
/// the frame rate once a frame at the full rate would get fewer bits per pixel
/// than they want, down to 30 and 15 fps.
fn quality_frame_rate(quality: QualityPreference, bitrate_kbps: u32, pixels: u64, full_rate: u32) -> u32 {
    let (bits_per_pixel, lowest_rate) = match quality {
        QualityPreference::Smoothness => return full_rate,
        QualityPreference::Unspecified | QualityPreference::Balanced => (0.04, 30),
        QualityPreference::Sharpness => (0.1, 15),
    };
    let affordable = bitrate_kbps as f64 * 1000.0 / (pixels as f64 * bits_per_pixel);
    (affordable as u32).clamp(lowest_rate.min(full_rate), full_rate)
}

#[cfg(test)]
mod tests {
    use super::*;

    const QHD: u64 = 2560 * 1440;

    #[test]
    fn smoothness_keeps_the_full_rate() {
        assert_eq!(quality_frame_rate(QualityPreference::Smoothness, 500, QHD, 60), 60);
    }

    #[test]
    fn balanced_lowers_the_rate_down_to_30() {
        assert_eq!(quality_frame_rate(QualityPreference::Balanced, 20_000, QHD, 60), 60);
        assert_eq!(quality_frame_rate(QualityPreference::Balanced, 6_000, QHD, 60), 40);
        assert_eq!(quality_frame_rate(QualityPreference::Balanced, 1_000, QHD, 60), 30);
    }

    #[test]
    fn sharpness_lowers_the_rate_down_to_15() {
        assert_eq!(quality_frame_rate(QualityPreference::Sharpness, 10_000, QHD, 60), 27);
        assert_eq!(quality_frame_rate(QualityPreference::Sharpness, 1_000, QHD, 60), 15);
    }

    #[test]
    fn the_lowest_rate_stays_below_a_lower_limit() {
        assert_eq!(quality_frame_rate(QualityPreference::Sharpness, 1_000, QHD, 10), 10);
    }
}
