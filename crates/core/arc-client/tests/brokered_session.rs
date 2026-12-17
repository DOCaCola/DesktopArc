// SPDX-License-Identifier: MPL-2.0

//! A brokered session between the client core and a test host through a
//! broker with a pinned self-signed certificate on this machine, design
//! document 19. The client enrolls with a user code, finds the host in its
//! account, and reaches the host's sign-in over signals that the broker
//! forwards and candidates that both sides trickle.

use std::path::Path;
use std::sync::Arc;
use std::time::Duration;

use arc_broker::config::Config;
use arc_broker::store::Store;
use arc_broker_link::enroll::{self, Device};
use arc_broker_link::{BrokerAddress, Link, LinkEvent, LinkSettings};
use arc_broker_proto::{DeviceRole, FromBroker, SessionId, ToBroker};
use arc_client::{
    AccountDelegate, AccountHost, AccountInfo, AccountStatus, BrokerAccount, BrokerConnectionMode, BrokerEnrollment,
    BrokerSettings, CaptureHint, ClientConfig, ClientSession, ClipboardOptions, ClipboardTransferUpdate,
    CodecPreference, ColorFormat, CursorImage, CursorPlacement, DecoderFormat, EnrollmentCode, EnrollmentDelegate,
    FileOptions, FileTransferId, FileTransferUpdate, GamepadFeedback, GamepadKind, HostAudioEndpoint, HostFileList,
    HostMicrophoneCable, LockKeyState, ParticipantPlacement, SessionDelegate, SessionEndWarningReason,
    SessionParticipant, SessionState, SignInOption, SpeakerLayout, StreamStatistics, TransferDirection, VideoCodecKind,
};
use arc_identity::{DeviceKey, Fingerprint, PeerRole, SoftwareKey, VerifyingKey};
use arc_proto::Message;
use arc_proto::channel::Channel;
use arc_proto::v1::{ControlMessage, SignInMethod};
use arc_session::paired::PairedDeviceStore;
use arc_session::resume::ResumeTokens;
use arc_session::signaling::{Signal, decode_device_key, sign_description, verify_description};
use arc_session::signin::{AuthError, Authenticator, RateLimiter, VerifiedAccount};
use arc_session::{HostAction, HostInfo, HostSession, SignInServices};
use arc_transport::{CandidatePolicy, Transport, TransportConfig, TransportEvent};
use crossbeam_channel::{Receiver, Sender};

const TIMEOUT: Duration = Duration::from_secs(30);
const HOST_NAME: &str = "Test Host";

/// Writes a self-signed certificate for the loopback address, starts the
/// broker with it, and returns the pinned broker address.
fn start_broker(runtime: &tokio::runtime::Runtime, directory: &Path) -> String {
    let generated = rcgen::generate_simple_self_signed(vec!["127.0.0.1".to_string()]).unwrap();
    let certificate = directory.join("cert.pem");
    let key = directory.join("key.pem");
    std::fs::write(&certificate, generated.cert.pem()).unwrap();
    std::fs::write(&key, generated.key_pair.serialize_pem()).unwrap();
    let port = std::net::TcpListener::bind("127.0.0.1:0").unwrap().local_addr().unwrap().port();
    let config = Config::parse(&format!(
        r#"
listen = "127.0.0.1:{port}"
public_url = "https://127.0.0.1:{port}/"
database = '{database}'

[tls]
certificate = '{certificate}'
key = '{key}'
"#,
        database = directory.join("broker.sqlite").display(),
        certificate = certificate.display(),
        key = key.display(),
    ))
    .unwrap();
    runtime.spawn(async move { arc_broker::serve(config).await.unwrap() });
    while std::net::TcpStream::connect(("127.0.0.1", port)).is_err() {
        std::thread::sleep(Duration::from_millis(10));
    }
    let pin = arc_broker::certificate_fingerprint(generated.cert.der());
    format!("https://127.0.0.1:{port}/#sha256={pin}")
}

struct NoAccounts;

impl Authenticator for NoAccounts {
    fn verify(&self, _user_name: &str, _password: &str) -> Result<VerifiedAccount, AuthError> {
        Err(AuthError::Rejected)
    }
}

/// A host that answers one brokered session up to its sign-in challenge,
/// with the handshake of the Windows host.
struct TestHost {
    key: Arc<SoftwareKey>,
    link: Link,
    session_id: Option<SessionId>,
    client_key: Option<VerifyingKey>,
    transport: Option<Transport>,
    session: Option<HostSession>,
    paired: PairedDeviceStore,
    limiter: RateLimiter,
    resume: ResumeTokens,
}

impl TestHost {
    fn run(mut self, from_broker: Receiver<LinkEvent>) {
        loop {
            let transport_events = self.transport.as_ref().map(|transport| transport.events().clone());
            crossbeam_channel::select! {
                recv(from_broker) -> event => match event {
                    Ok(LinkEvent::Message(message)) => self.broker_message(message),
                    Ok(_) => {}
                    Err(_) => return,
                },
                recv(transport_events.unwrap_or_else(crossbeam_channel::never)) -> event => match event {
                    Ok(event) => self.transport_event(event),
                    Err(_) => return,
                },
            }
        }
    }

    fn send(&self, signal: Signal) {
        let session_id = self.session_id.clone().expect("signals follow the incoming session");
        self.link.send(ToBroker::Signal { session_id, signal: serde_json::to_value(&signal).unwrap() });
    }

    fn broker_message(&mut self, message: FromBroker) {
        match message {
            FromBroker::Incoming { session_id, .. } => self.session_id = Some(session_id),
            FromBroker::Signal { signal, .. } => match serde_json::from_value(signal).unwrap() {
                Signal::Hello { device_key, .. } => self.client_key = Some(decode_device_key(&device_key).unwrap()),
                Signal::Offer { sdp, signature } => self.answer(&sdp, &signature),
                Signal::Candidate { candidate } => self
                    .transport
                    .as_ref()
                    .expect("candidates follow the offer")
                    .add_remote_candidate(candidate)
                    .unwrap(),
                Signal::Answer { .. } | Signal::Bye { .. } => {}
            },
            _ => {}
        }
    }

    fn answer(&mut self, sdp: &str, signature: &str) {
        let client_key = self.client_key.expect("the hello comes before the offer");
        verify_description(&client_key, PeerRole::Client, sdp, signature).unwrap();
        let transport = Transport::start(TransportConfig {
            ice_ports: 0..=0,
            initial_bitrate_kbps: 2_000,
            ice_servers: Vec::new(),
            candidate_policy: CandidatePolicy::All,
            proxy: None,
            port_mapping: false,
        })
        .unwrap();
        let answer = transport.accept_offer(sdp.to_string()).unwrap();
        let signature = sign_description(&*self.key, PeerRole::Host, &answer).unwrap();
        self.send(Signal::Answer { sdp: answer, signature });
        let info = HostInfo {
            device_name: HOST_NAME.into(),
            app_version: "test".into(),
            encoders: Vec::new(),
            sign_in_methods: vec![SignInMethod::HostAccount],
            max_displays: 1,
            instance_id: 1,
            mac_addresses: Vec::new(),
            pen_input: false,
            touch_input: false,
            gamepad_input: false,
            host_chooses_codec: false,
            console_sign_in: false,
        };
        let host_fingerprint = Fingerprint::of(self.key.verifying_key());
        self.session = Some(HostSession::new(info, host_fingerprint, client_key, None));
        self.transport = Some(transport);
    }

    fn transport_event(&mut self, event: TransportEvent) {
        match event {
            TransportEvent::LocalCandidate(candidate) => self.send(Signal::Candidate { candidate }),
            TransportEvent::ChannelData(Channel::Control, data) => {
                let message = ControlMessage::decode(data.as_slice()).unwrap();
                let mut services = SignInServices {
                    authenticator: &NoAccounts,
                    paired: &mut self.paired,
                    limiter: &mut self.limiter,
                    resume: &mut self.resume,
                    now: std::time::Instant::now(),
                    unix_time: 0,
                    computer_in_use: false,
                };
                let session = self.session.as_mut().expect("control messages follow the answer");
                for action in session.handle(message, &mut services, 0) {
                    if let HostAction::Send(body) = action {
                        let reply = ControlMessage { body: Some(body) }.encode_to_vec();
                        self.transport.as_ref().unwrap().send(Channel::Control, reply).unwrap();
                    }
                }
            }
            _ => {}
        }
    }
}

/// Enrolls a host with a token and runs it on a thread of its own.
fn start_host(runtime: &tokio::runtime::Runtime, address: &BrokerAddress, token: &str, directory: &Path) -> String {
    let key = Arc::new(SoftwareKey::generate());
    let device =
        Device { key: key.clone(), role: DeviceRole::Host, name: HOST_NAME.into(), platform: "windows".into() };
    let enrolled = runtime.block_on(enroll::with_token(address, None, &device, token)).unwrap();
    let settings = LinkSettings {
        address: address.clone(),
        proxy: None,
        key: key.clone(),
        name: HOST_NAME.into(),
        platform: "windows".into(),
    };
    let (link, mut events) = Link::start(runtime.handle(), settings, Vec::new);
    let (forward, from_broker) = crossbeam_channel::unbounded();
    runtime.spawn(async move {
        while let Some(event) = events.recv().await {
            if forward.send(event).is_err() {
                return;
            }
        }
    });
    let host = TestHost {
        key,
        link,
        session_id: None,
        client_key: None,
        transport: None,
        session: None,
        paired: PairedDeviceStore::load(&directory.join("paired.json")).unwrap(),
        limiter: RateLimiter::default(),
        resume: ResumeTokens::default(),
    };
    std::thread::spawn(move || host.run(from_broker));
    enrolled.device_id
}

enum AccountEvent {
    Status(AccountStatus),
    Hosts(Vec<AccountHost>),
    Code(EnrollmentCode),
    Enrolled(AccountInfo),
    Failed(String),
}

struct AccountEvents(Sender<AccountEvent>);

impl AccountDelegate for AccountEvents {
    fn on_status(&self, status: AccountStatus) {
        let _ = self.0.send(AccountEvent::Status(status));
    }

    fn on_hosts(&self, hosts: Vec<AccountHost>) {
        let _ = self.0.send(AccountEvent::Hosts(hosts));
    }
}

impl EnrollmentDelegate for AccountEvents {
    fn on_code(&self, code: EnrollmentCode) {
        let _ = self.0.send(AccountEvent::Code(code));
    }

    fn on_enrolled(&self, account: AccountInfo) {
        let _ = self.0.send(AccountEvent::Enrolled(account));
    }

    fn on_failed(&self, message: String) {
        let _ = self.0.send(AccountEvent::Failed(message));
    }
}

/// Passes the session states to the test and ignores everything else.
struct States(Sender<SessionState>);

impl SessionDelegate for States {
    fn on_state(&self, state: SessionState) {
        let _ = self.0.send(state);
    }
    fn on_cursor_image(&self, _image: CursorImage) {}
    fn on_cursor_cached(&self, _hash: u64) {}
    fn on_cursor_position(&self, _position: CursorPlacement) {}
    fn on_lock_keys(&self, _state: LockKeyState) {}
    fn on_error(&self, _message: String) {}
    fn on_statistics(&self, _statistics: StreamStatistics) {}
    fn on_clipboard_offer(&self, _sequence: u64, _mimes: Vec<String>, _sensitive: bool) {}
    fn on_clipboard_data(&self, _sequence: u64, _mime: String, _data: Vec<u8>) {}
    fn on_clipboard_cancelled(&self, _sequence: u64) {}
    fn on_clipboard_files(&self, _sequence: u64, _files: HostFileList) {}
    fn on_clipboard_read(&self, _sequence: u64, _mimes: Vec<String>) {}
    fn on_clipboard_transfer(&self, _direction: TransferDirection, _sequence: u64, _update: ClipboardTransferUpdate) {}
    fn on_input_ownership(&self, _owns_input: bool) {}
    fn on_connection_interrupted(&self, _interrupted: bool) {}
    fn on_capture_hint(&self, _hint: CaptureHint) {}
    fn on_host_audio_endpoints(&self, _endpoints: Vec<HostAudioEndpoint>, _cable: Option<HostMicrophoneCable>) {}
    fn on_host_log(&self, _name: String, _size: u64, _text: String) {}
    fn on_microphone_sending(&self, _sending: bool) {}
    fn on_microphone_unavailable(&self, _message: String) {}
    fn on_file_transfer(&self, _transfer: FileTransferId, _update: FileTransferUpdate) {}
    fn on_host_files_unavailable(&self, _request: u64, _message: String) {}
    fn on_session_end_warning(&self, _reason: SessionEndWarningReason, _seconds_left: u32, _withdrawn: bool) {}
    fn on_gamepad_status(&self, _index: u32, _attached: bool, _emulated: GamepadKind, _message: String) {}

    fn on_console_sign_in_result(&self, _signed_in: bool, _message: String) {}
    fn on_gamepad_feedback(&self, _feedback: GamepadFeedback) {}
    fn on_participants(&self, _participants: Vec<SessionParticipant>) {}
    fn on_participant_pointer(&self, _pointer: ParticipantPlacement) {}
}

fn client_config(key_path: String) -> ClientConfig {
    ClientConfig {
        host: HOST_NAME.into(),
        port: arc_proto::DEFAULT_SIGNALING_PORT,
        key_path,
        device_name: "Test Mac".into(),
        pinned_fingerprint: None,
        codec: CodecPreference::Automatic,
        color_format: ColorFormat::Yuv420Bit8,
        decoders: vec![DecoderFormat { codec: VideoCodecKind::H264, format: ColorFormat::Yuv420Bit8 }],
        speakers: SpeakerLayout::Stereo,
        clipboard: ClipboardOptions {
            send_to_host: false,
            receive_from_host: false,
            max_format_bytes: 0,
            sync_sensitive: false,
        },
        files: FileOptions { send_to_host: false, receive_from_host: false, receive_folder: String::new() },
        start_observing: true,
        screens: Vec::new(),
    }
}

#[test]
fn a_client_reaches_a_host_of_its_account_through_the_broker() {
    let directory = tempfile::tempdir().unwrap();
    let runtime = tokio::runtime::Runtime::new().unwrap();
    // The test's store creates the database before the broker opens it.
    let store = Store::open(&directory.path().join("broker.sqlite")).unwrap();
    let account = store.add_account("ann@example.com", "Ann", "correct horse battery", 0).unwrap().unwrap();
    store.add_enrollment_token("host-token", account.id, arc_broker::unix_now() + 3600).unwrap();
    let broker_url = start_broker(&runtime, directory.path());
    let address = BrokerAddress::parse(&broker_url).unwrap();
    let host_device_id = start_host(&runtime, &address, "host-token", directory.path());

    // The client enrolls with a code, which Ann approves.
    let settings = BrokerSettings {
        broker_url,
        proxy: None,
        key_path: directory.path().join("client-key").to_string_lossy().into_owned(),
        device_name: "Test Mac".into(),
        connection_mode: BrokerConnectionMode::Automatic,
    };
    let (events_tx, events) = crossbeam_channel::unbounded();
    let enrollment = BrokerEnrollment::start(settings.clone(), Arc::new(AccountEvents(events_tx))).unwrap();
    loop {
        match events.recv_timeout(TIMEOUT).unwrap() {
            AccountEvent::Code(code) => assert!(store.decide(&code.user_code, account.id, true).unwrap()),
            AccountEvent::Enrolled(info) => {
                assert_eq!(info.email, "ann@example.com");
                break;
            }
            AccountEvent::Failed(message) => panic!("the enrollment failed: {message}"),
            AccountEvent::Status(_) | AccountEvent::Hosts(_) => unreachable!("the enrollment reports no account"),
        }
    }
    drop(enrollment);

    // The account lists the host once it is online.
    let (events_tx, events) = crossbeam_channel::unbounded();
    let broker_account = BrokerAccount::connect(settings, Arc::new(AccountEvents(events_tx))).unwrap();
    let host = loop {
        match events.recv_timeout(TIMEOUT).unwrap() {
            AccountEvent::Hosts(hosts) => {
                if let Some(host) = hosts.into_iter().find(|host| host.device_id == host_device_id && host.online) {
                    break host;
                }
            }
            AccountEvent::Status(AccountStatus::Removed) => panic!("the broker does not know the client"),
            _ => {}
        }
    };
    assert_eq!(host.name, HOST_NAME);
    assert_eq!(host.platform, Some(arc_client::HostPlatform::Windows));

    // The session reaches the host's sign-in, with the host key from the account.
    let (states_tx, states) = crossbeam_channel::unbounded();
    let mut config = client_config(directory.path().join("client-key").to_string_lossy().into_owned());
    config.pinned_fingerprint = Some(host.fingerprint.clone());
    let session = ClientSession::connect_brokered(config, broker_account, host.device_id, Arc::new(States(states_tx)));
    loop {
        match states.recv_timeout(TIMEOUT).unwrap() {
            SessionState::AwaitingSignIn { host: identity, options } => {
                assert_eq!(identity.name, HOST_NAME);
                assert_eq!(identity.fingerprint, host.fingerprint);
                assert_eq!(options, vec![SignInOption::HostAccount]);
                break;
            }
            SessionState::Closed { end, reason } => panic!("the session ended: {end:?} {reason}"),
            _ => {}
        }
    }
    session.disconnect();
}
