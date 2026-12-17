// SPDX-License-Identifier: MPL-2.0

//! Connects to a host through arc-client, signs in with a host account or
//! as a paired device, streams one monitor for a while, and writes the
//! received video to a file. It prints the host's clipboard text and can
//! put text on the host's clipboard, and it sends files to the host and
//! receives the host's files, also as files on the clipboard. It can
//! connect a game controller, press its buttons, move its sticks and
//! triggers, and unplug it.
//!
//! The password comes from the `ARC_PASSWORD` environment variable, so it
//! stays out of the command line and the shell history.
//!
//! With `--broker` the probe reaches a host of its account through the
//! broker, design document 19, and enrolls with a code it prints when the
//! broker does not know its key.

use std::f32::consts::TAU;
use std::ffi::c_void;
use std::fs::File;
use std::io::Write;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex, OnceLock, Weak};
use std::time::{Duration, Instant};

use anyhow::{Context, bail};
use arc_client::audio::{arc_client_read_audio, arc_client_write_microphone};
use arc_client::video::arc_client_set_video_sink;
use arc_client::{
    AccountDelegate, AccountHost, AccountInfo, AccountStatus, AudioSettings, Bandwidth, BrokerAccount,
    BrokerConnectionMode, BrokerEnrollment, BrokerSettings, CaptureHint, ClientConfig, ClientSession, ClipboardData,
    ClipboardOptions, ClipboardTransferUpdate, CodecPreference, ColorFormat, CursorImage, CursorPlacement,
    DecoderFormat, EnrollmentCode, EnrollmentDelegate, FileOptions, FileTransferId, FileTransferUpdate,
    GamepadFeedback, GamepadInfo, GamepadInput, GamepadKind, HostAudioEndpoint, HostFileList, HostMicrophoneCable,
    LockKeyState, ParticipantPlacement, PlacedVirtualDisplay, QualityPreference, SessionDelegate,
    SessionEndWarningReason, SessionParticipant, SessionState, SpeakerLayout, StreamStatistics, StreamedDisplayInfo,
    TouchContact, TransferDirection, VideoCodecKind, VideoSettings, VirtualDisplaySize, device_fingerprint,
};
use arc_clipboard::{DEFAULT_MAX_FORMAT_BYTES, MIME_FILE_LIST, MIME_TEXT};
use arc_proto::gamepad;
use clap::Parser;
use crossbeam_channel::{RecvTimeoutError, Sender};

/// Time each step before streaming may take.
const STEP_TIMEOUT: Duration = Duration::from_secs(30);
/// Time between the controller inputs of --gamepad.
const GAMEPAD_STEP: Duration = Duration::from_secs(1);
/// Time between the touch frames of --touch, about one per video frame at 60 frames/s.
const TOUCH_STEP: Duration = Duration::from_millis(16);

#[derive(Parser)]
struct Args {
    /// Host name or IP address, or with --broker the name or device ID of a host of the account.
    host: String,
    #[arg(long, default_value_t = arc_proto::DEFAULT_SIGNALING_PORT)]
    port: u16,
    /// Broker address, such as https://broker.example.com/#sha256=<hex>.
    #[arg(long)]
    broker: Option<String>,
    /// Candidates of a brokered session, automatic, direct, or relay.
    #[arg(long, value_parser = parse_connection_mode, default_value = "automatic", requires = "broker")]
    connection_mode: BrokerConnectionMode,
    /// HTTP proxy for the broker and for TURN over TCP and TLS.
    #[arg(long, requires = "broker")]
    proxy: Option<String>,
    /// Account on the host, whose password comes from ARC_PASSWORD. Without
    /// it the probe signs in as a paired device.
    #[arg(long, conflicts_with = "ask")]
    user: Option<String>,
    /// Asks the person signed in at the host to allow the session, naming
    /// the asker with this name, and waits up to 70 seconds for the answer.
    #[arg(long)]
    ask: Option<String>,
    /// Asks only to watch the host with --ask.
    #[arg(long, requires = "ask")]
    ask_view_only: bool,
    /// Indexes of the host monitors to stream, repeated for several.
    #[arg(long = "monitor", default_values_t = [0])]
    monitors: Vec<u32>,
    /// Seconds to stream.
    #[arg(long, default_value_t = 10)]
    seconds: u64,
    /// File for the received video, in Annex B for H.264 and HEVC and as an
    /// OBU stream with temporal delimiters for AV1.
    #[arg(long)]
    output: Option<PathBuf>,
    /// File with the probe's device key, created on first use.
    #[arg(long, default_value = "arc-probe.key")]
    key: PathBuf,
    /// Hex fingerprint of the host key, which the probe prints on first use.
    #[arg(long)]
    pin: Option<String>,
    /// The codecs to offer, automatic, h264, hevc, or av1. Automatic offers
    /// AV1, HEVC, and H.264.
    #[arg(long, value_parser = parse_codec, default_value = "automatic")]
    codec: CodecPreference,
    /// The color format to ask for first, 420-8, 444-8, 420-10, or 444-10.
    /// The probe also offers 4:2:0 8-bit.
    #[arg(long, value_parser = parse_color_format, default_value = "420-8")]
    color_format: ColorFormat,
    /// Moves the host pointer across the middle of the display once video
    /// runs. With --observe in a shared session, the other clients see the
    /// probe's pointer move instead.
    #[arg(long)]
    move_pointer: bool,
    /// Drops the connection this many seconds after video starts, as a network failure would, to test reconnecting.
    #[arg(long)]
    drop_after: Option<u64>,
    /// Pauses the first display's video this many seconds after video starts, and resumes it 3 seconds later.
    #[arg(long)]
    pause_after: Option<u64>,
    /// Holds the video at this rate in kbit/s.
    #[arg(long)]
    fixed_kbps: Option<u32>,
    /// Frames per second at most.
    #[arg(long, default_value_t = 0)]
    frame_rate_limit: u32,
    /// What the host gives up first when bandwidth runs short, balanced,
    /// smoothness or sharpness.
    #[arg(long, value_parser = parse_quality, default_value = "balanced")]
    quality: QualityPreference,
    /// Turns host sound on and writes it to this file as 48 kHz 32-bit
    /// float in the channels of --speakers, pulled in 10 ms blocks like an
    /// audio output.
    #[arg(long)]
    sound: Option<PathBuf>,
    /// The speakers the probe reports for host sound, stereo, 5.1, or 7.1.
    #[arg(long, value_parser = parse_speakers, default_value = "stereo")]
    speakers: SpeakerLayout,
    /// Captures this host output device, by an ID the probe printed, in
    /// place of the host's default.
    #[arg(long, requires = "sound")]
    sound_endpoint: Option<String>,
    /// Streams a virtual display of this size, such as 1920x1080, in place
    /// of host monitors. Repeats for several displays side by side from
    /// left to right, the first one primary. Needs the virtual display
    /// driver on the host.
    #[arg(long = "virtual-display", value_parser = parse_size, conflicts_with = "monitors")]
    virtual_displays: Vec<(u32, u32)>,
    /// Asks the host to keep the --virtual-display displays after the probe disconnects.
    #[arg(long, requires = "virtual_displays")]
    keep_virtual_display: bool,
    /// Puts this text on the host's clipboard after the sign-in.
    #[arg(long)]
    clipboard: Option<String>,
    /// Offers the --clipboard text and the --copy files by type only and sends them when the host pastes.
    #[arg(long)]
    clipboard_on_demand: bool,
    /// Starts the session view-only.
    #[arg(long)]
    observe: bool,
    /// Removes the probe's pairing on the host once video runs, which ends the session.
    #[arg(long)]
    remove_access: bool,
    /// Prints the end of the host's logs once video runs.
    #[arg(long)]
    host_log: bool,
    /// Turns the microphone on and sends a quiet 440 Hz tone, mono at 48 kHz
    /// in 10 ms blocks, while the session takes it. Needs a session that
    /// owns input and a host with a microphone cable.
    #[arg(long, conflicts_with = "observe")]
    microphone: bool,
    /// Sends this file or folder to the host once video runs. Repeats for several items in one transfer.
    #[arg(long = "send", conflicts_with = "observe")]
    send: Vec<PathBuf>,
    /// Takes the files the host sends into this folder.
    #[arg(long)]
    receive_folder: Option<PathBuf>,
    /// Puts this file or folder on the host's clipboard after the sign-in,
    /// for the host's apps to paste. Repeats for several items.
    #[arg(long = "copy", conflicts_with = "observe")]
    copy: Vec<PathBuf>,
    /// Fetches the files on the host's clipboard into this folder whenever the host copies files.
    #[arg(long)]
    paste_files: Option<PathBuf>,
    /// Connects an Xbox controller at index 0 with no buttons held and its
    /// sticks centered, and prints the host's answer and rumble. Once the
    /// video streams, it presses buttons and moves the sticks and triggers
    /// one step a second, releases everything, and unplugs the controller.
    /// Needs a session that owns input and a host that creates virtual
    /// controllers.
    #[arg(long, conflicts_with = "observe")]
    gamepad: bool,
    /// Once the video streams, pinches two fingers apart in the middle of
    /// the first display, holds them still for a second, lifts them, and
    /// swipes one finger up. Needs a session that owns input and a host
    /// that takes touch input.
    #[arg(long, conflicts_with = "observe")]
    touch: bool,
    /// Types this text on the host once the video streams, as Unicode
    /// characters past the host's keyboard layout. Needs a session that
    /// owns input.
    #[arg(long, conflicts_with = "observe")]
    text: Option<String>,
    /// Presses these keys together after --text, as HID usages of the
    /// keyboard page in decimal or with 0x, repeated for a combination,
    /// such as 0x3E for F5. Needs a session that owns input.
    #[arg(long, value_parser = parse_usage, conflicts_with = "observe")]
    press: Vec<u16>,
    /// Signs in this account at the host's sign-in screen, or unlocks it at
    /// the lock screen, with the password from ARC_CONSOLE_PASSWORD, and
    /// prints the host's answer. Needs a host that offers it.
    #[arg(long, conflicts_with = "observe")]
    console_sign_in: Option<String>,
}

/// Forwards states to the main thread, prints cursor and clipboard updates,
/// answers the host's pastes of an on-demand offer, and fetches the files the host copies.
struct Printer {
    states: Sender<SessionState>,
    session: OnceLock<Weak<ClientSession>>,
    clipboard: Option<String>,
    copy: Vec<String>,
    paste_files: Option<PathBuf>,
}

impl SessionDelegate for Printer {
    fn on_state(&self, state: SessionState) {
        let _ = self.states.send(state);
    }

    fn on_cursor_image(&self, image: CursorImage) {
        // A color channel above its alpha only occurs with straight alpha.
        let straight =
            image.argb.chunks_exact(4).filter(|pixel| pixel[1..].iter().any(|&channel| channel > pixel[0])).count();
        let translucent = image.argb.chunks_exact(4).filter(|pixel| pixel[0] > 0 && pixel[0] < 255).count();
        println!(
            "cursor shape {:016x}: {}x{}, hotspot {},{}, inverting {}, translucent pixels {}, with a channel above alpha {}",
            image.hash,
            image.width,
            image.height,
            image.hotspot_x,
            image.hotspot_y,
            !image.inversion_mask.is_empty(),
            translucent,
            straight
        );
    }

    fn on_cursor_cached(&self, hash: u64) {
        println!("cursor shape {hash:016x} again");
    }

    fn on_cursor_position(&self, _position: CursorPlacement) {}

    fn on_lock_keys(&self, state: LockKeyState) {
        println!("lock keys: caps {}, num {}, scroll {}", state.caps_lock, state.num_lock, state.scroll_lock);
    }

    fn on_error(&self, message: String) {
        println!("host error: {message}");
    }

    fn on_statistics(&self, statistics: StreamStatistics) {
        let route = statistics.route.map_or("not chosen yet".to_string(), |route| {
            let relay =
                route.relay.map_or(String::new(), |relay| format!(" through {} over {}", relay.server, relay.protocol));
            format!("{} {} to {}{relay}", route.protocol, route.local_address, route.remote_address)
        });
        println!(
            "statistics display {}: target {} kbit/s, estimate {}, sent {}, received {} at {:.1} frames/s, encoded {} frames, encode p50 {} us, keyframe requests {}, round trip {:.2} ms, loss {:.1} %, route {}",
            statistics.display,
            statistics.target_kbps,
            statistics.estimate_kbps,
            statistics.sent_kbps,
            statistics.received_kbps,
            statistics.received_fps,
            statistics.encoded_frames,
            statistics.encode_p50_us,
            statistics.keyframe_requests,
            statistics.round_trip_us as f32 / 1000.0,
            statistics.loss_fraction * 100.0,
            route
        );
    }

    fn on_clipboard_offer(&self, sequence: u64, mimes: Vec<String>, sensitive: bool) {
        println!("host clipboard offer {sequence}: {mimes:?}, sensitive {sensitive}");
    }

    fn on_clipboard_data(&self, sequence: u64, mime: String, data: Vec<u8>) {
        match mime.as_str() {
            MIME_TEXT => println!("host clipboard {sequence} text: {:?}", String::from_utf8_lossy(&data)),
            _ => println!("host clipboard {sequence} {mime}: {} bytes", data.len()),
        }
    }

    fn on_clipboard_cancelled(&self, sequence: u64) {
        println!("host clipboard {sequence} cancelled");
    }

    fn on_clipboard_transfer(&self, direction: TransferDirection, sequence: u64, update: ClipboardTransferUpdate) {
        if !matches!(update, ClipboardTransferUpdate::Progress { .. }) {
            println!("clipboard {direction:?} {sequence}: {update:?}");
        }
    }

    fn on_clipboard_files(&self, sequence: u64, files: HostFileList) {
        println!(
            "host clipboard {sequence} files: list {}, {:?}, {} entries, {} bytes",
            files.list, files.names, files.entry_count, files.total_bytes
        );
        let (Some(folder), Some(session)) = (&self.paste_files, self.session.get().and_then(Weak::upgrade)) else {
            return;
        };
        let entries = (0..files.entry_count).collect();
        let request = session.request_host_files(files.list, entries, folder.to_string_lossy().into_owned());
        println!("fetching the host's files with request {request}");
    }

    fn on_host_files_unavailable(&self, request: u64, message: String) {
        println!("host files of request {request} unavailable: {message}");
    }

    fn on_input_ownership(&self, owns_input: bool) {
        println!("owns input: {owns_input}");
    }

    fn on_connection_interrupted(&self, interrupted: bool) {
        println!("connection interrupted: {interrupted}");
    }

    fn on_capture_hint(&self, hint: CaptureHint) {
        println!("capture hint: {hint:?}");
    }

    fn on_host_log(&self, name: String, size: u64, text: String) {
        let lines: Vec<&str> = text.lines().collect();
        println!("host log {name}: {size} bytes, {} bytes received, last lines:", text.len());
        for line in &lines[lines.len().saturating_sub(5)..] {
            println!("  {line}");
        }
    }

    fn on_host_audio_endpoints(
        &self,
        endpoints: Vec<HostAudioEndpoint>,
        microphone_cable: Option<HostMicrophoneCable>,
    ) {
        for endpoint in endpoints {
            let marker = if endpoint.is_default { " (default)" } else { "" };
            println!("host sound output: {}{marker}, ID {}", endpoint.name, endpoint.id);
        }
        match microphone_cable {
            Some(cable) => println!("host microphone cable: {} to {}", cable.render_name, cable.capture_name),
            None => println!("host microphone cable: none"),
        }
    }

    fn on_microphone_sending(&self, sending: bool) {
        println!("microphone sending: {sending}");
    }

    fn on_microphone_unavailable(&self, message: String) {
        println!("microphone unavailable: {message}");
    }

    fn on_file_transfer(&self, transfer: FileTransferId, update: FileTransferUpdate) {
        println!("file transfer {:?} {}: {update:?}", transfer.direction, transfer.number);
    }

    fn on_session_end_warning(&self, reason: SessionEndWarningReason, seconds_left: u32, withdrawn: bool) {
        match withdrawn {
            true => println!("session end warning withdrawn ({reason:?})"),
            false => println!("session ends in {seconds_left} s ({reason:?})"),
        }
    }

    fn on_gamepad_status(&self, index: u32, attached: bool, emulated: GamepadKind, message: String) {
        match attached {
            true => println!("controller {index} attached as {emulated:?}"),
            false => println!("controller {index} refused: {message}"),
        }
    }

    fn on_console_sign_in_result(&self, signed_in: bool, message: String) {
        match signed_in {
            true => println!("signed in at the host's sign-in screen"),
            false => println!("not signed in at the host's sign-in screen: {message}"),
        }
    }

    fn on_gamepad_feedback(&self, feedback: GamepadFeedback) {
        println!("controller feedback {feedback:?}");
    }

    fn on_participants(&self, participants: Vec<SessionParticipant>) {
        for participant in participants {
            println!(
                "participant {} {} on {} ({:?}){}{}",
                participant.id,
                participant.name,
                participant.device_name,
                participant.role,
                if participant.owns_input { ", has control" } else { "" },
                if participant.is_you { ", this client" } else { "" },
            );
        }
    }

    fn on_participant_pointer(&self, pointer: ParticipantPlacement) {
        println!("participant {} pointer {pointer:?}", pointer.participant);
    }

    fn on_clipboard_read(&self, sequence: u64, mimes: Vec<String>) {
        println!("host pastes {mimes:?} of offer {sequence}");
        let Some(session) = self.session.get().and_then(Weak::upgrade) else {
            return;
        };
        let formats = self
            .clipboard
            .iter()
            .filter(|_| mimes.iter().any(|mime| mime == MIME_TEXT))
            .map(|text| ClipboardData { mime: MIME_TEXT.into(), data: text.clone().into_bytes() })
            .collect();
        let files = match mimes.iter().any(|mime| mime == MIME_FILE_LIST) {
            true => self.copy.clone(),
            false => Vec::new(),
        };
        session.provide_clipboard(sequence, formats, files);
    }
}

#[derive(Default)]
struct VideoStats {
    file: Option<File>,
    frames: u64,
    keyframes: u64,
    bytes: u64,
    codec: u32,
    first_at: Option<Instant>,
}

static VIDEO: OnceLock<Mutex<VideoStats>> = OnceLock::new();

/// The video sink's number for AV1.
const AV1_SINK_CODEC: u32 = 3;
/// An OBU of type 2 with its size field set and an empty payload.
const AV1_TEMPORAL_DELIMITER: [u8; 2] = [0x12, 0x00];

unsafe extern "C" fn on_video(
    _context: *mut c_void,
    _display: u32,
    codec: u32,
    keyframe: bool,
    _capture_us: u64,
    data: *const u8,
    len: usize,
) {
    // arc-client passes an access unit that stays valid for the call.
    let data = unsafe { std::slice::from_raw_parts(data, len) };
    let mut stats = VIDEO.get().expect("the sink is set after the stats").lock().unwrap();
    stats.first_at.get_or_insert_with(Instant::now);
    stats.frames += 1;
    stats.keyframes += u64::from(keyframe);
    stats.bytes += len as u64;
    stats.codec = codec;
    if let Some(file) = stats.file.as_mut() {
        // The transport drops AV1's temporal delimiters, which mark where each
        // temporal unit starts in an OBU stream.
        let delimiter: &[u8] = if codec == AV1_SINK_CODEC { &AV1_TEMPORAL_DELIMITER } else { &[] };
        if let Err(error) = file.write_all(delimiter).and_then(|()| file.write_all(data)) {
            eprintln!("video file write failed: {error}");
            stats.file = None;
        }
    }
}

fn main() -> anyhow::Result<()> {
    tracing_subscriber::fmt().with_env_filter(tracing_subscriber::EnvFilter::from_default_env()).init();
    let args = Args::parse();
    let password = match &args.user {
        Some(_) => std::env::var("ARC_PASSWORD").context("set ARC_PASSWORD to the account's password")?,
        None => String::new(),
    };
    let console_password = match &args.console_sign_in {
        Some(_) => std::env::var("ARC_CONSOLE_PASSWORD")
            .context("set ARC_CONSOLE_PASSWORD to the password of the account to sign in at the host")?,
        None => String::new(),
    };
    let key_path = args.key.to_string_lossy().into_owned();
    println!("device fingerprint {}", device_fingerprint(key_path.clone())?);
    let file = args.output.as_deref().map(File::create).transpose().context("the output file cannot be created")?;
    let _ = VIDEO.set(Mutex::new(VideoStats { file, ..Default::default() }));

    let brokered = match &args.broker {
        Some(broker_url) => {
            let settings = BrokerSettings {
                broker_url: broker_url.clone(),
                proxy: args.proxy.clone(),
                key_path: key_path.clone(),
                device_name: "arc-probe".into(),
                connection_mode: args.connection_mode,
            };
            Some(open_account(settings, &args.host)?)
        }
        None => None,
    };
    let (states_tx, states) = crossbeam_channel::unbounded();
    let config = ClientConfig {
        host: args.host.clone(),
        port: args.port,
        key_path,
        device_name: "arc-probe".into(),
        pinned_fingerprint: brokered.as_ref().map(|(_, host)| host.fingerprint.clone()).or(args.pin.clone()),
        codec: args.codec,
        color_format: args.color_format,
        decoders: probe_decoders(),
        speakers: args.speakers,
        clipboard: ClipboardOptions {
            send_to_host: args.clipboard.is_some() || !args.copy.is_empty(),
            receive_from_host: true,
            max_format_bytes: DEFAULT_MAX_FORMAT_BYTES,
            sync_sensitive: false,
        },
        files: FileOptions {
            send_to_host: !args.send.is_empty() || !args.copy.is_empty(),
            receive_from_host: args.receive_folder.is_some() || args.paste_files.is_some(),
            receive_folder: args
                .receive_folder
                .as_ref()
                .or(args.paste_files.as_ref())
                .map(|folder| folder.to_string_lossy().into_owned())
                .unwrap_or_default(),
        },
        start_observing: args.observe,
        screens: Vec::new(),
    };
    let copy: Vec<String> = args.copy.iter().map(|path| path.to_string_lossy().into_owned()).collect();
    let printer = Arc::new(Printer {
        states: states_tx,
        session: OnceLock::new(),
        clipboard: args.clipboard.clone(),
        copy: copy.clone(),
        paste_files: args.paste_files.clone(),
    });
    let session = match brokered {
        Some((account, host)) => ClientSession::connect_brokered(config, account, host.device_id, printer.clone()),
        None => ClientSession::connect(config, printer.clone()),
    };
    let _ = printer.session.set(Arc::downgrade(&session));
    arc_client_set_video_sink(session.id(), Some(on_video), std::ptr::null_mut());
    session.set_video_settings(VideoSettings {
        bandwidth: args.fixed_kbps.map_or(Bandwidth::Automatic, |kbps| Bandwidth::Fixed { kbps }),
        quality: args.quality,
        frame_rate_limit: args.frame_rate_limit,
    });
    let sound = args
        .sound
        .as_ref()
        .map(|path| {
            session.set_audio_settings(AudioSettings {
                enabled: true,
                high_quality: false,
                sync_delay_ms: 0,
                low_latency: false,
                endpoint_id: args.sound_endpoint.clone(),
            });
            File::create(path).with_context(|| format!("{} cannot be created", path.display()))
        })
        .transpose()?
        .map(|file| pull_sound(session.id(), file, speaker_count(args.speakers)));
    let tone = args.microphone.then(|| {
        session.set_microphone(true);
        send_tone(session.id())
    });
    if args.gamepad {
        session.gamepad_connected(GamepadInfo {
            index: 0,
            kind: GamepadKind::Xbox,
            name: "arc-probe controller".into(),
            motion: false,
            touchpad: false,
            rumble: true,
            trigger_rumble: true,
            light: false,
        });
        session.send_gamepad(GamepadInput {
            index: 0,
            buttons: 0,
            left_x: 0,
            left_y: 0,
            right_x: 0,
            right_y: 0,
            left_trigger: 0,
            right_trigger: 0,
            motion: None,
            touches: Vec::new(),
        });
    }
    // The session offers the text and the files once it signs in.
    let text: Vec<ClipboardData> = args
        .clipboard
        .iter()
        .map(|text| ClipboardData { mime: MIME_TEXT.into(), data: text.clone().into_bytes() })
        .collect();
    match (text.is_empty() && copy.is_empty(), args.clipboard_on_demand) {
        (true, _) => {}
        (false, true) => {
            let mut mimes: Vec<String> = text.iter().map(|format| format.mime.clone()).collect();
            if !copy.is_empty() {
                mimes.push(MIME_FILE_LIST.into());
            }
            session.clipboard_types_changed(mimes, false);
        }
        (false, false) => session.clipboard_changed(text, copy, false),
    }

    let mut stop_at: Option<Instant> = None;
    let mut drop_at: Option<Instant> = None;
    let mut pause_at: Option<Instant> = None;
    let mut resume_at: Option<Instant> = None;
    let mut gamepad_at: Option<Instant> = None;
    let mut gamepad_steps = gamepad_sequence().into_iter();
    let mut first_display = 0;
    let mut leaving = false;
    // A failed sign-in, reported once the session has closed and said goodbye to the host.
    let mut sign_in_failure: Option<anyhow::Error> = None;
    // Grows while the person at the host decides on an attended request.
    let mut step_timeout = STEP_TIMEOUT;
    let outcome = loop {
        let next = [stop_at, drop_at, pause_at, resume_at, gamepad_at].into_iter().flatten().min();
        let wait = next.map_or(step_timeout, |at| at.saturating_duration_since(Instant::now()));
        let state = match states.recv_timeout(wait) {
            Ok(state) => state,
            Err(RecvTimeoutError::Timeout) if drop_at.is_some_and(|at| at <= Instant::now()) => {
                println!("dropping the connection");
                drop_at = None;
                session.drop_connection();
                continue;
            }
            Err(RecvTimeoutError::Timeout) if pause_at.is_some_and(|at| at <= Instant::now()) => {
                println!("pausing display {first_display}");
                pause_at = None;
                resume_at = Some(Instant::now() + Duration::from_secs(3));
                session.set_video_paused(first_display, true);
                continue;
            }
            Err(RecvTimeoutError::Timeout) if resume_at.is_some_and(|at| at <= Instant::now()) => {
                println!("resuming display {first_display}");
                resume_at = None;
                session.set_video_paused(first_display, false);
                continue;
            }
            Err(RecvTimeoutError::Timeout) if gamepad_at.is_some_and(|at| at <= Instant::now()) => {
                match gamepad_steps.next() {
                    Some((step, input)) => {
                        println!("controller 0: {step}");
                        session.send_gamepad(input);
                        gamepad_at = Some(Instant::now() + GAMEPAD_STEP);
                    }
                    None => {
                        println!("controller 0: unplugged");
                        session.gamepad_disconnected(0);
                        gamepad_at = None;
                    }
                }
                continue;
            }
            Err(RecvTimeoutError::Timeout) if !leaving => {
                leaving = true;
                stop_at = Some(Instant::now() + Duration::from_secs(5));
                session.disconnect();
                continue;
            }
            Err(_) => break Err(anyhow::anyhow!("the session did not close")),
        };
        match state {
            SessionState::Connecting => println!("connecting to {}:{}", args.host, args.port),
            SessionState::AwaitingSignIn { host, options } => {
                println!("host {} ({}), sign-in options {options:?}", host.name, host.short_id);
                if host.first_use {
                    println!("first use, fingerprint {}", host.fingerprint_display);
                    println!("pin with --pin {}", host.fingerprint);
                }
                match (&args.user, &args.ask) {
                    (Some(user), _) => session.sign_in(user.clone(), password.clone(), false),
                    (None, Some(name)) => session.sign_in_attended(name.clone(), !args.ask_view_only),
                    (None, None) => session.sign_in_paired_device(),
                }
            }
            SessionState::AwaitingApproval => {
                println!("waiting for the person at the host to answer");
                step_timeout = Duration::from_secs(70);
            }
            SessionState::SignInFailed { failure, message, retry_after_seconds } => {
                sign_in_failure = Some(anyhow::anyhow!(
                    "sign-in failed, {failure:?}: {message} (retry after {retry_after_seconds} s)"
                ));
                leaving = true;
                stop_at = Some(Instant::now() + Duration::from_secs(5));
                session.disconnect();
            }
            SessionState::SignedIn {
                account,
                role,
                monitors,
                mac_addresses,
                virtual_display,
                virtual_display_absence,
                pen_input,
                touch_input,
                gamepad_input,
                host_chooses_codec,
                console_sign_in,
            } => {
                println!("signed in as {account} ({role:?}), Wake-on-LAN addresses {mac_addresses:?}");
                println!(
                    "virtual displays: {virtual_display:?} {virtual_display_absence:?}, pen input: {pen_input}, \
                     touch input: {touch_input}, controllers: {gamepad_input}, \
                     host chooses codec: {host_chooses_codec}, console sign-in: {console_sign_in}"
                );
                for monitor in &monitors {
                    println!(
                        "  monitor {}: {} {}x{} at {},{}{}",
                        monitor.index,
                        monitor.name,
                        monitor.width,
                        monitor.height,
                        monitor.x,
                        monitor.y,
                        if monitor.primary { ", primary" } else { "" }
                    );
                }
                if args.virtual_displays.is_empty() {
                    session.request_host_displays(args.monitors.clone());
                } else {
                    let mut x = 0;
                    let displays = args
                        .virtual_displays
                        .iter()
                        .map(|&(width, height)| {
                            let size = VirtualDisplaySize { width, height, refresh_mhz: 0, scale_percent: 100 };
                            let display = PlacedVirtualDisplay { size, x, y: 0 };
                            x += width as i32;
                            display
                        })
                        .collect();
                    session.request_virtual_displays(displays, Vec::new(), args.keep_virtual_display, false);
                }
                if let Some(user) = &args.console_sign_in {
                    session.console_sign_in(user.clone(), console_password.clone());
                }
            }
            SessionState::Streaming { displays, monitors, virtual_displays, notice } => {
                println!("streaming {}", if virtual_displays { "virtual displays" } else { "host displays" });
                for monitor in &monitors {
                    println!(
                        "host monitor {}: {} {}x{} at {},{}{}{}",
                        monitor.index,
                        monitor.name,
                        monitor.width,
                        monitor.height,
                        monitor.x,
                        monitor.y,
                        if monitor.primary { " primary" } else { "" },
                        if monitor.is_virtual { " virtual" } else { "" }
                    );
                }
                for display in &displays {
                    println!(
                        "streaming display {} of monitor {}: {:?} {:?}{} {}x{} @ {} mHz from {}",
                        display.display,
                        display.monitor_index,
                        display.codec,
                        display.color_format,
                        if display.hdr { " HDR" } else { "" },
                        display.width,
                        display.height,
                        display.refresh_mhz,
                        display.encoder
                    );
                }
                if !notice.is_empty() {
                    println!("notice: {notice}");
                }
                if stop_at.is_none() {
                    stop_at = Some(Instant::now() + Duration::from_secs(args.seconds));
                    drop_at = args.drop_after.map(|seconds| Instant::now() + Duration::from_secs(seconds));
                    pause_at = args.pause_after.map(|seconds| Instant::now() + Duration::from_secs(seconds));
                    first_display = displays.first().map_or(0, |display| display.display);
                    if let (true, Some(display)) = (args.move_pointer, displays.first()) {
                        move_pointer(&session, display);
                    }
                    if let (true, Some(display)) = (args.touch, displays.first()) {
                        touch_gestures(&session, display.display);
                    }
                    if let Some(text) = &args.text {
                        println!("typing {} characters", text.chars().count());
                        session.send_text(text.clone());
                    }
                    if !args.press.is_empty() {
                        println!("pressing keys {:?}", args.press);
                        session.send_key_combination(args.press.clone());
                    }
                    if args.gamepad {
                        gamepad_at = Some(Instant::now() + GAMEPAD_STEP);
                    }
                    if args.remove_access {
                        println!("removing the probe's access");
                        session.remove_my_access();
                    }
                    if args.host_log {
                        session.request_host_log();
                    }
                    if !args.send.is_empty() {
                        session.send_files(args.send.iter().map(|path| path.to_string_lossy().into_owned()).collect());
                    }
                }
            }
            SessionState::Reconnecting { attempt, reason } => println!("reconnecting, attempt {attempt}: {reason}"),
            SessionState::Closed { end, reason } => {
                println!("closed ({end:?}): {reason}");
                break sign_in_failure.map_or(Ok(()), Err);
            }
        }
    };

    let stats = VIDEO.get().expect("set above").lock().unwrap();
    let seconds = stats.first_at.map_or(0.0, |at| at.elapsed().as_secs_f64());
    println!(
        "video: {} frames, {} keyframes, {} bytes, codec {}, {:.1} frames/s, {:.0} kbit/s",
        stats.frames,
        stats.keyframes,
        stats.bytes,
        stats.codec,
        stats.frames as f64 / seconds.max(0.001),
        stats.bytes as f64 * 8.0 / 1000.0 / seconds.max(0.001)
    );
    outcome?;
    if let Some((stop, puller)) = sound {
        stop.store(true, Ordering::Relaxed);
        let (blocks, blocks_with_sound, peaks) = puller.join().expect("the sound thread does not panic")?;
        let peaks: Vec<String> = peaks.iter().map(|peak| format!("{peak:.3}")).collect();
        println!("sound: {blocks} blocks of 10 ms, {blocks_with_sound} with sound, peaks per channel {peaks:?}");
    }
    if let Some((stop, sender)) = tone {
        stop.store(true, Ordering::Relaxed);
        let taken = sender.join().expect("the tone thread does not panic");
        println!("microphone: the session took {} ms of the tone", taken / 48);
    }
    if stats.frames == 0 {
        bail!("no video arrived");
    }
    Ok(())
}

type SoundSummary = anyhow::Result<(u32, u32, Vec<f32>)>;

/// Pulls 10 ms of sound every 10 ms, as an audio output's render callback
/// would, until told to stop. Reports the blocks, those with sound, and the
/// peak of each channel in the order of `arc_client_read_audio`.
fn pull_sound(
    session_id: u64,
    mut file: File,
    channels: usize,
) -> (Arc<AtomicBool>, std::thread::JoinHandle<SoundSummary>) {
    let stop = Arc::new(AtomicBool::new(false));
    let stopped = stop.clone();
    let puller = std::thread::spawn(move || {
        let mut block = vec![0f32; 480 * channels];
        let (mut blocks, mut blocks_with_sound, mut peaks) = (0, 0, vec![0f32; channels]);
        let start = Instant::now();
        while !stopped.load(Ordering::Relaxed) {
            // The buffer holds 480 frames of `channels` samples.
            let frames = unsafe { arc_client_read_audio(session_id, block.as_mut_ptr(), 480, channels) };
            blocks += 1;
            if frames > 0 {
                blocks_with_sound += 1;
            }
            for frame in block.chunks_exact(channels) {
                for (peak, sample) in peaks.iter_mut().zip(frame) {
                    *peak = peak.max(sample.abs());
                }
            }
            let bytes: Vec<u8> = block.iter().flat_map(|sample| sample.to_le_bytes()).collect();
            file.write_all(&bytes)?;
            std::thread::sleep(
                (start + Duration::from_millis(10 * blocks as u64)).saturating_duration_since(Instant::now()),
            );
        }
        Ok((blocks, blocks_with_sound, peaks))
    });
    (stop, puller)
}

fn speaker_count(speakers: SpeakerLayout) -> usize {
    match speakers {
        SpeakerLayout::Stereo => 2,
        SpeakerLayout::Surround51 => 6,
        SpeakerLayout::Surround71 => 8,
    }
}

/// Writes 10 ms of a 440 Hz tone every 10 ms, as an audio input's callback
/// would, until told to stop. Reports the frames the session took.
fn send_tone(session_id: u64) -> (Arc<AtomicBool>, std::thread::JoinHandle<usize>) {
    let stop = Arc::new(AtomicBool::new(false));
    let stopped = stop.clone();
    let sender = std::thread::spawn(move || {
        const FRAMES: usize = 480;
        let mut block = [0f32; FRAMES];
        let mut blocks = 0;
        let mut taken = 0;
        let start = Instant::now();
        while !stopped.load(Ordering::Relaxed) {
            for (index, sample) in block.iter_mut().enumerate() {
                let frame = (blocks * FRAMES + index) % 48_000;
                *sample = 0.1 * (TAU * 440.0 * frame as f32 / 48_000.0).sin();
            }
            // The block holds FRAMES mono frames.
            taken += unsafe { arc_client_write_microphone(session_id, block.as_ptr(), FRAMES) };
            blocks += 1;
            std::thread::sleep(
                (start + Duration::from_millis(10 * blocks as u64)).saturating_duration_since(Instant::now()),
            );
        }
        taken
    });
    (stop, sender)
}

/// The inputs of the controller at index 0 that --gamepad sends one step
/// apart, each with what the host should see.
fn gamepad_sequence() -> Vec<(&'static str, GamepadInput)> {
    let neutral = GamepadInput {
        index: 0,
        buttons: 0,
        left_x: 0,
        left_y: 0,
        right_x: 0,
        right_y: 0,
        left_trigger: 0,
        right_trigger: 0,
        motion: None,
        touches: Vec::new(),
    };
    vec![
        ("A pressed", GamepadInput { buttons: gamepad::SOUTH, ..neutral.clone() }),
        ("B pressed", GamepadInput { buttons: gamepad::EAST, ..neutral.clone() }),
        (
            "D-pad up and left shoulder pressed",
            GamepadInput { buttons: gamepad::DPAD_UP | gamepad::LEFT_SHOULDER, ..neutral.clone() },
        ),
        ("left stick full right", GamepadInput { left_x: i16::MAX, ..neutral.clone() }),
        ("right stick full up", GamepadInput { right_y: i16::MAX, ..neutral.clone() }),
        ("left trigger full", GamepadInput { left_trigger: u16::MAX, ..neutral.clone() }),
        ("right trigger half", GamepadInput { right_trigger: u16::MAX / 2, ..neutral.clone() }),
        ("everything released", neutral),
    ]
}

/// Moves the pointer from a quarter to three quarters of the width along the middle.
fn move_pointer(session: &ClientSession, display: &StreamedDisplayInfo) {
    for step in 0..=20u16 {
        session.send_pointer(display.display, 16_384 + step * 1_638, 32_768);
        std::thread::sleep(Duration::from_millis(25));
    }
}

/// Pinches two fingers apart in the middle of the display, holds them still
/// for a second, lifts them, and swipes one finger up.
fn touch_gestures(session: &ClientSession, display: u32) {
    let finger = |id, x, y| TouchContact { id, display, x, y };
    println!("touch: pinching out");
    for step in 0..=20u16 {
        let spread = 2_000 + step * 600;
        session.send_touch(vec![finger(0, 32_768 - spread, 32_768), finger(1, 32_768 + spread, 32_768)]);
        std::thread::sleep(TOUCH_STEP);
    }
    println!("touch: holding still");
    std::thread::sleep(Duration::from_secs(1));
    session.send_touch(Vec::new());
    std::thread::sleep(Duration::from_millis(500));
    println!("touch: swiping up");
    for step in 0..=20u16 {
        session.send_touch(vec![finger(0, 32_768, 49_152 - step * 1_200)]);
        std::thread::sleep(TOUCH_STEP);
    }
    session.send_touch(Vec::new());
}

/// Reads a size written as WIDTHxHEIGHT.
fn parse_size(text: &str) -> Result<(u32, u32), String> {
    let (width, height) = text.split_once('x').ok_or("the size needs the form WIDTHxHEIGHT")?;
    let number = |part: &str| part.parse::<u32>().map_err(|error| format!("{part}: {error}"));
    Ok((number(width)?, number(height)?))
}

fn parse_quality(text: &str) -> Result<QualityPreference, String> {
    match text {
        "balanced" => Ok(QualityPreference::Balanced),
        "smoothness" => Ok(QualityPreference::Smoothness),
        "sharpness" => Ok(QualityPreference::Sharpness),
        other => Err(format!("{other}: use balanced, smoothness or sharpness")),
    }
}

fn parse_speakers(text: &str) -> Result<SpeakerLayout, String> {
    match text {
        "stereo" => Ok(SpeakerLayout::Stereo),
        "5.1" => Ok(SpeakerLayout::Surround51),
        "7.1" => Ok(SpeakerLayout::Surround71),
        other => Err(format!("{other}: use stereo, 5.1 or 7.1")),
    }
}

fn parse_codec(text: &str) -> Result<CodecPreference, String> {
    match text {
        "automatic" => Ok(CodecPreference::Automatic),
        "h264" => Ok(CodecPreference::H264),
        "hevc" => Ok(CodecPreference::Hevc),
        "av1" => Ok(CodecPreference::Av1),
        other => Err(format!("{other}: use automatic, h264, hevc or av1")),
    }
}

fn parse_usage(text: &str) -> Result<u16, String> {
    let parsed = match text.strip_prefix("0x") {
        Some(hex) => u16::from_str_radix(hex, 16),
        None => text.parse(),
    };
    parsed.map_err(|error| format!("{text}: {error}"))
}

fn parse_connection_mode(text: &str) -> Result<BrokerConnectionMode, String> {
    match text {
        "automatic" => Ok(BrokerConnectionMode::Automatic),
        "direct" => Ok(BrokerConnectionMode::DirectOnly),
        "relay" => Ok(BrokerConnectionMode::RelayOnly),
        other => Err(format!("{other}: use automatic, direct or relay")),
    }
}

/// What the broker account and the enrollment report to the probe.
enum AccountEvent {
    Status(AccountStatus),
    Hosts(Vec<AccountHost>),
    Code(EnrollmentCode),
    Enrolled(AccountInfo),
    Failed(String),
}

struct AccountEvents(Sender<AccountEvent>);

impl AccountEvents {
    fn send(&self, event: AccountEvent) {
        // The probe stops listening once it has picked the host.
        let _ = self.0.send(event);
    }
}

impl AccountDelegate for AccountEvents {
    fn on_status(&self, status: AccountStatus) {
        self.send(AccountEvent::Status(status));
    }

    fn on_hosts(&self, hosts: Vec<AccountHost>) {
        self.send(AccountEvent::Hosts(hosts));
    }
}

impl EnrollmentDelegate for AccountEvents {
    fn on_code(&self, code: EnrollmentCode) {
        self.send(AccountEvent::Code(code));
    }

    fn on_enrolled(&self, account: AccountInfo) {
        self.send(AccountEvent::Enrolled(account));
    }

    fn on_failed(&self, message: String) {
        self.send(AccountEvent::Failed(message));
    }
}

/// Connects to the broker, enrolls this device first when the broker does
/// not know it, and picks the online host with the device ID or name `host`.
fn open_account(settings: BrokerSettings, host: &str) -> anyhow::Result<(Arc<BrokerAccount>, AccountHost)> {
    loop {
        let (events_tx, events) = crossbeam_channel::unbounded();
        let account = BrokerAccount::connect(settings.clone(), Arc::new(AccountEvents(events_tx)))?;
        loop {
            match events.recv_timeout(STEP_TIMEOUT).context("the broker did not answer")? {
                AccountEvent::Status(AccountStatus::Connecting) => println!("connecting to the broker"),
                AccountEvent::Status(AccountStatus::Connected { account }) => {
                    println!(
                        "signed in to {} <{}> as device {}",
                        account.display_name, account.email, account.device_id
                    )
                }
                AccountEvent::Status(AccountStatus::Removed) => break,
                AccountEvent::Hosts(hosts) => {
                    for entry in &hosts {
                        let presence = if entry.online { "online" } else { "offline" };
                        println!("host {} {} {} {presence}", entry.device_id, entry.name, entry.fingerprint_display);
                    }
                    let Some(entry) = hosts.into_iter().find(|entry| entry.device_id == host || entry.name == host)
                    else {
                        bail!("the account has no host {host}");
                    };
                    if !entry.online {
                        bail!("the host {host} is offline");
                    }
                    return Ok((account, entry));
                }
                AccountEvent::Code(_) | AccountEvent::Enrolled(_) | AccountEvent::Failed(_) => {
                    unreachable!("the account reports no enrollment")
                }
            }
        }
        drop(account);
        enroll(&settings)?;
    }
}

/// Adds this device to an account with a code the user approves on the broker's website.
fn enroll(settings: &BrokerSettings) -> anyhow::Result<()> {
    let (events_tx, events) = crossbeam_channel::unbounded();
    let _enrollment = BrokerEnrollment::start(settings.clone(), Arc::new(AccountEvents(events_tx)))?;
    loop {
        match events.recv().context("the enrollment stopped")? {
            AccountEvent::Code(code) => println!(
                "the broker does not know this device. Open {} and enter {}, or open {} (valid for {} s)",
                code.verification_uri, code.user_code, code.verification_uri_complete, code.expires_in
            ),
            AccountEvent::Enrolled(account) => {
                println!("enrolled in {} <{}> as device {}", account.display_name, account.email, account.device_id);
                return Ok(());
            }
            AccountEvent::Failed(message) => bail!("the enrollment failed: {message}"),
            AccountEvent::Status(_) | AccountEvent::Hosts(_) => unreachable!("the enrollment reports no account"),
        }
    }
}

fn parse_color_format(text: &str) -> Result<ColorFormat, String> {
    match text {
        "420-8" => Ok(ColorFormat::Yuv420Bit8),
        "444-8" => Ok(ColorFormat::Yuv444Bit8),
        "420-10" => Ok(ColorFormat::Yuv420Bit10),
        "444-10" => Ok(ColorFormat::Yuv444Bit10),
        other => Err(format!("{other}: use 420-8, 444-8, 420-10 or 444-10")),
    }
}

/// The probe records video without decoding it, so it takes every codec in every format.
fn probe_decoders() -> Vec<DecoderFormat> {
    let codecs = [VideoCodecKind::Av1, VideoCodecKind::Hevc, VideoCodecKind::H264];
    let formats =
        [ColorFormat::Yuv420Bit8, ColorFormat::Yuv444Bit8, ColorFormat::Yuv420Bit10, ColorFormat::Yuv444Bit10];
    formats.into_iter().flat_map(|format| codecs.map(|codec| DecoderFormat { codec, format })).collect()
}
