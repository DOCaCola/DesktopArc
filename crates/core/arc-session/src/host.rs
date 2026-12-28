// SPDX-License-Identifier: MPL-2.0

//! The host side of a session from the client's hello to streaming.

use std::net::IpAddr;
use std::time::Instant;

use arc_identity::{Fingerprint, VerifyingKey};
use arc_proto::v1::control_message::Body;
use arc_proto::v1::sign_in::Method;
use arc_proto::v1::{
    ClockReply, Codec, CodecCapability, ConsoleSignIn, ControlMessage, DisplayRequest, ErrorCode, ErrorReport,
    FocusLockKeys, FrameTimes, GamepadArrived, GamepadKind, GamepadStatus, Hello, InputOwnership, Platform, Role,
    SignIn, SignInChallenge, SignInFailure, SignInMethod, SignInResult, StreamSettings, VideoPause,
};
use rand::RngCore;

use crate::paired::{PairedDevice, PairedDeviceStore};
use crate::resume::{ResumeGrant, ResumeTokens};
use crate::signin::{AuthError, Authenticator, RateLimiter, VerifiedAccount};

/// Controllers per session, design document 11.
pub const MAX_GAMEPADS: u32 = 4;

/// What the host announces in its hello.
#[derive(Clone, Debug)]
pub struct HostInfo {
    pub device_name: String,
    pub app_version: String,
    pub encoders: Vec<CodecCapability>,
    pub sign_in_methods: Vec<SignInMethod>,
    pub max_displays: u32,
    /// Random for each start of the host, design document 05.
    pub instance_id: u64,
    /// Adapter addresses for Wake-on-LAN, sent to clients that signed in.
    pub mac_addresses: Vec<String>,
    /// The host injects pen records, design document 17.
    pub pen_input: bool,
    /// The host injects touch frames, design document 17.
    pub touch_input: bool,
    /// The host creates virtual game controllers, design document 11.
    pub gamepad_input: bool,
    /// The host ignores the codec its clients prefer.
    pub host_chooses_codec: bool,
    /// The host signs in accounts at its sign-in and lock screens, design document 06.
    pub console_sign_in: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SessionState {
    AwaitingHello,
    AwaitingSignIn,
    /// The person at the host decides on an attended request, design document 06.
    AwaitingApproval,
    SignedIn,
    Ended,
}

/// How a session signed in, for the audit log.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SignInKind {
    HostAccount,
    PairedDevice,
    ResumeToken,
    AttendedApproval,
}

/// Host-wide sign-in state that every session shares.
pub struct SignInServices<'a> {
    pub authenticator: &'a dyn Authenticator,
    pub paired: &'a mut PairedDeviceStore,
    pub limiter: &'a mut RateLimiter,
    pub resume: &'a mut ResumeTokens,
    pub now: Instant,
    /// Seconds since the Unix epoch, for pairing records.
    pub unix_time: u64,
    /// Someone uses the host's own keyboard or mouse, and the host refuses
    /// new sessions meanwhile. A resuming session continues.
    pub computer_in_use: bool,
}

/// A client asks the person signed in at the host to allow its session.
#[derive(Clone, Debug, PartialEq)]
pub struct ApprovalRequest {
    /// The asking person's name, as their client account names them.
    pub requester_name: String,
    /// The client's device name from its hello.
    pub device_name: String,
    pub fingerprint: Fingerprint,
    /// The client asks to control the host, otherwise only to watch.
    pub control: bool,
}

/// How the person at the host answered an attended request.
#[derive(Clone, Debug, PartialEq)]
pub enum ApprovalAnswer {
    /// The person allowed the session. `control` grants control when the
    /// client asked for it, and `account` names the console session's user.
    Allowed { control: bool, account: String },
    /// The person declined.
    Declined,
    /// The person did not answer in time.
    NotAnswered,
    /// The person is answering another request.
    Busy,
    /// No one is signed in at the console, or it is locked.
    NoOnePresent,
}

/// What the host has to do after a control message.
#[derive(Clone, Debug, PartialEq)]
pub enum HostAction {
    /// Send this message on the control channel.
    Send(Body),
    /// Sign-in succeeded. The host sends its display offer next.
    SignedIn {
        role: Role,
        account: String,
        kind: SignInKind,
    },
    /// Sign-in failed, for the log and the audit log. `failure` is the code
    /// the client got.
    SignInFailed {
        kind: SignInKind,
        failure: SignInFailure,
        reason: String,
    },
    /// Show the request to the person at the host and pass their answer to
    /// `HostSession::approval_answered`. The host closes the request after 60
    /// seconds as not answered, and when the session ends.
    AskApproval(ApprovalRequest),
    DisplayRequest(DisplayRequest),
    StreamSettings(StreamSettings),
    /// The client gave up input, so held keys and buttons must be released.
    InputReleased,
    SecureAttention,
    FocusLockKeys(FocusLockKeys),
    FrameTimes(FrameTimes),
    /// The client hides or shows a display's video, design document 13.
    VideoPause(VideoPause),
    /// The client removes its own pairing, and the session ends.
    RemoveAccess,
    /// An owner asks for the end of the host's logs.
    SendLogs,
    /// The client turns its microphone on or off. Only a session that owns
    /// input gets to turn it on.
    Microphone(bool),
    /// The input owner's controller connected. The host creates a virtual
    /// controller and answers with `GamepadStatus`.
    GamepadArrived(GamepadArrived),
    /// The input owner's controller with this index disconnected.
    GamepadRemoved(u32),
    /// The input owner asks to sign in an account at the host's sign-in or
    /// lock screen. The host answers with `ConsoleSignInResult`.
    ConsoleSignIn(ConsoleSignIn),
    /// End the session after sending this report.
    End(ErrorReport),
}

pub struct HostSession {
    info: HostInfo,
    host_fingerprint: Fingerprint,
    client_key: VerifyingKey,
    client_fingerprint: Fingerprint,
    client_address: Option<IpAddr>,
    challenge: [u8; 32],
    state: SessionState,
    client_hello: Option<Hello>,
    role: Role,
    account: String,
    owns_input: bool,
    resume_token: Option<String>,
    /// When the first sign-in of this session happened, carried across resumes.
    signed_in_at: Option<Instant>,
    /// The client of an attended request asked for control.
    approval_control: bool,
    /// A sign-in takes input for an owner or controller. A shared session
    /// turns this off while another client owns input, design document 18.
    input_on_sign_in: bool,
}

impl HostSession {
    pub fn new(
        info: HostInfo,
        host_fingerprint: Fingerprint,
        client_key: VerifyingKey,
        client_address: Option<IpAddr>,
    ) -> HostSession {
        let mut challenge = [0u8; 32];
        rand::rngs::OsRng.fill_bytes(&mut challenge);
        HostSession {
            info,
            host_fingerprint,
            client_fingerprint: Fingerprint::of(&client_key),
            client_key,
            client_address,
            challenge,
            state: SessionState::AwaitingHello,
            client_hello: None,
            role: Role::Unspecified,
            account: String::new(),
            owns_input: false,
            resume_token: None,
            signed_in_at: None,
            approval_control: false,
            input_on_sign_in: true,
        }
    }

    pub fn state(&self) -> SessionState {
        self.state
    }

    pub fn client_hello(&self) -> Option<&Hello> {
        self.client_hello.as_ref()
    }

    /// The codec the client prefers, unless the host picks codecs itself.
    pub fn preferred_codec(&self) -> Option<Codec> {
        self.client_hello
            .as_ref()
            .map(Hello::preferred_codec)
            .filter(|codec| *codec != Codec::Unspecified && !self.info.host_chooses_codec)
    }

    pub fn client_fingerprint(&self) -> Fingerprint {
        self.client_fingerprint
    }

    pub fn role(&self) -> Role {
        self.role
    }

    pub fn account(&self) -> &str {
        &self.account
    }

    pub fn resume_token(&self) -> Option<&str> {
        self.resume_token.as_deref()
    }

    /// When the session first signed in. A resumed session keeps the time
    /// of the sign-in before the connection dropped.
    pub fn signed_in_at(&self) -> Option<Instant> {
        self.signed_in_at
    }

    /// Keyboard, mouse, and clipboard reach the host only from a signed-in
    /// owner or controller that owns input.
    pub fn may_control(&self) -> bool {
        self.state == SessionState::SignedIn && self.owns_input && matches!(self.role, Role::Owner | Role::Controller)
    }

    pub fn end(&mut self) {
        self.state = SessionState::Ended;
    }

    /// Whether the next sign-in takes input. A client that joins a shared
    /// session while another client owns input starts without it.
    pub fn set_input_on_sign_in(&mut self, take_input: bool) {
        self.input_on_sign_in = take_input;
    }

    /// Takes input away because another client of a shared session took it.
    pub fn release_input(&mut self) -> Vec<HostAction> {
        self.input_ownership(false)
    }

    pub fn handle(
        &mut self,
        message: ControlMessage,
        services: &mut SignInServices<'_>,
        now_us: u64,
    ) -> Vec<HostAction> {
        let Some(body) = message.body else {
            return vec![invalid("control message without a body")];
        };
        match (self.state, body) {
            (SessionState::AwaitingHello, Body::Hello(hello)) => self.hello(hello),
            (SessionState::AwaitingSignIn, Body::SignIn(sign_in)) => self.sign_in(sign_in, services),
            (_, Body::ClockProbe(probe)) => vec![HostAction::Send(Body::ClockReply(ClockReply {
                client_send_us: probe.client_send_us,
                host_receive_us: now_us,
                host_send_us: now_us,
            }))],
            (SessionState::SignedIn, body) => self.signed_in(body),
            (SessionState::Ended, _) => Vec::new(),
            (_, _) => vec![HostAction::Send(Body::Error(ErrorReport {
                code: ErrorCode::NotSignedIn as i32,
                message: "sign in first".into(),
                update_side: String::new(),
                displays: Vec::new(),
            }))],
        }
    }

    fn hello(&mut self, hello: Hello) -> Vec<HostAction> {
        if let Err(report) = crate::version::check(hello.protocol_major, hello.protocol_minor) {
            self.state = SessionState::Ended;
            return vec![HostAction::End(report)];
        }
        self.client_hello = Some(hello);
        self.state = SessionState::AwaitingSignIn;
        let host_hello = Hello {
            protocol_major: arc_proto::PROTOCOL_MAJOR,
            protocol_minor: arc_proto::PROTOCOL_MINOR,
            platform: Platform::Windows as i32,
            device_name: self.info.device_name.clone(),
            app_version: self.info.app_version.clone(),
            screens: Vec::new(),
            codecs: self.info.encoders.clone(),
            sign_in_methods: self.info.sign_in_methods.iter().map(|method| *method as i32).collect(),
            max_displays: self.info.max_displays,
            instance_id: self.info.instance_id,
            pen_input: self.info.pen_input,
            touch_input: self.info.touch_input,
            gamepad_input: self.info.gamepad_input,
            audio_channels: 0,
            preferred_codec: Codec::Unspecified as i32,
            host_chooses_codec: self.info.host_chooses_codec,
            console_sign_in: self.info.console_sign_in,
        };
        vec![
            HostAction::Send(Body::Hello(host_hello)),
            HostAction::Send(Body::SignInChallenge(SignInChallenge { challenge: self.challenge.to_vec() })),
        ]
    }

    fn sign_in(&mut self, sign_in: SignIn, services: &mut SignInServices<'_>) -> Vec<HostAction> {
        let Some(method) = sign_in.method else {
            return vec![invalid("sign-in without a method")];
        };
        let (kind, enabled) = match &method {
            Method::HostAccount(_) => {
                (SignInKind::HostAccount, self.info.sign_in_methods.contains(&SignInMethod::HostAccount))
            }
            Method::PairedDevice(_) => {
                (SignInKind::PairedDevice, self.info.sign_in_methods.contains(&SignInMethod::PairedDevice))
            }
            // A resume token continues a session that already signed in with an enabled method.
            Method::ResumeToken(_) => (SignInKind::ResumeToken, true),
            Method::Attended(_) => {
                (SignInKind::AttendedApproval, self.info.sign_in_methods.contains(&SignInMethod::AttendedApproval))
            }
        };
        if !enabled {
            let reason = "this sign-in method is turned off on the host";
            return self.reject(kind, (SignInFailure::MethodDisabled, reason.into()), false, services);
        }
        if let Some(remaining) = services.limiter.locked(self.client_fingerprint, self.client_address, services.now) {
            let result = SignInResult {
                success: false,
                message: "too many failed attempts".into(),
                retry_after_seconds: remaining.as_secs().max(1) as u32,
                failure: SignInFailure::TooManyAttempts as i32,
                ..Default::default()
            };
            return vec![
                HostAction::Send(Body::SignInResult(result)),
                HostAction::SignInFailed { kind, failure: SignInFailure::TooManyAttempts, reason: "locked".into() },
            ];
        }
        // The person using the host computer is the one an attended request asks.
        if services.computer_in_use && !matches!(kind, SignInKind::ResumeToken | SignInKind::AttendedApproval) {
            let reason = "someone is using the host computer";
            return self.reject(kind, (SignInFailure::ComputerInUse, reason.into()), false, services);
        }
        let now = services.now;
        let outcome = match method {
            Method::Attended(request) => return self.ask_approval(request.requester_name, request.control),
            Method::HostAccount(credentials) => self
                .host_account(&credentials.user_name, &credentials.password, credentials.pair_device, services)
                .map(|account| (account, now)),
            Method::PairedDevice(proof) => self.paired_device(&proof.signature, services).map(|account| (account, now)),
            Method::ResumeToken(token) => services
                .resume
                .redeem(&token, self.client_fingerprint, services.now)
                .map(|grant| (VerifiedAccount { name: grant.account, role: grant.role }, grant.signed_in_at))
                .ok_or_else(|| (SignInFailure::ResumeExpired, "the resume token is unknown or expired".into())),
        };
        match outcome {
            Ok((account, signed_in_at)) => self.accept(account, signed_in_at, kind, services),
            Err(rejection) => self.reject(kind, rejection, true, services),
        }
    }

    fn host_account(
        &self,
        user_name: &str,
        password: &str,
        pair_device: bool,
        services: &mut SignInServices<'_>,
    ) -> Result<VerifiedAccount, Rejection> {
        let rejection = |error: AuthError| (error.failure(), error.to_string());
        if password.is_empty() {
            return Err(rejection(AuthError::EmptyPassword));
        }
        let account = services.authenticator.verify(user_name, password).map_err(rejection)?;
        if pair_device {
            let device_name = self.client_hello.as_ref().map(|hello| hello.device_name.clone()).unwrap_or_default();
            let record = PairedDevice {
                fingerprint: self.client_fingerprint.to_hex(),
                device_name,
                account: account.name.clone(),
                role: account.role as i32,
                paired_at: services.unix_time,
            };
            if let Err(error) = services.paired.pair(record) {
                tracing::warn!(%error, "pairing could not be saved");
            }
        }
        Ok(account)
    }

    fn paired_device(&self, signature: &[u8], services: &mut SignInServices<'_>) -> Result<VerifiedAccount, Rejection> {
        let device = services
            .paired
            .get(&self.client_fingerprint)
            .ok_or_else(|| (SignInFailure::NotPaired, "this device is not paired".into()))?;
        let role = Role::try_from(device.role)
            .map_err(|_| (SignInFailure::HostError, "the pairing record is invalid".to_string()))?;
        arc_identity::verify_challenge(&self.client_key, &self.host_fingerprint, &self.challenge, signature)
            .map_err(|_| (SignInFailure::NotPaired, "the device proof is invalid".to_string()))?;
        Ok(VerifiedAccount { name: device.account.clone(), role })
    }

    fn ask_approval(&mut self, requester_name: String, control: bool) -> Vec<HostAction> {
        self.state = SessionState::AwaitingApproval;
        self.approval_control = control;
        let device_name = self.client_hello.as_ref().map(|hello| hello.device_name.clone()).unwrap_or_default();
        vec![HostAction::AskApproval(ApprovalRequest {
            requester_name,
            device_name,
            fingerprint: self.client_fingerprint,
            control,
        })]
    }

    /// The person at the host answered the request of `HostAction::AskApproval`.
    /// An allowed session gets the controller role when the client asked for
    /// control and the person granted it, and the viewer role otherwise.
    /// A decline counts toward the rate limit.
    pub fn approval_answered(&mut self, answer: ApprovalAnswer, services: &mut SignInServices<'_>) -> Vec<HostAction> {
        if self.state != SessionState::AwaitingApproval {
            return Vec::new();
        }
        self.state = SessionState::AwaitingSignIn;
        let kind = SignInKind::AttendedApproval;
        match answer {
            ApprovalAnswer::Allowed { control, account } => {
                let role = if control && self.approval_control { Role::Controller } else { Role::Viewer };
                self.accept(VerifiedAccount { name: account, role }, services.now, kind, services)
            }
            ApprovalAnswer::Declined => {
                let reason = "the person at the host declined the request".to_string();
                self.reject(kind, (SignInFailure::Declined, reason), true, services)
            }
            ApprovalAnswer::NotAnswered => {
                let reason = "the person at the host did not answer in time".to_string();
                self.reject(kind, (SignInFailure::NotAnswered, reason), true, services)
            }
            ApprovalAnswer::Busy => {
                let reason = "the person at the host is answering another request, try again shortly".to_string();
                // The client did nothing wrong, it only asked while another request was open.
                self.reject(kind, (SignInFailure::Busy, reason), false, services)
            }
            ApprovalAnswer::NoOnePresent => {
                let reason = "no one is signed in at the host to ask".to_string();
                self.reject(kind, (SignInFailure::NoOnePresent, reason), false, services)
            }
        }
    }

    fn accept(
        &mut self,
        account: VerifiedAccount,
        signed_in_at: Instant,
        kind: SignInKind,
        services: &mut SignInServices<'_>,
    ) -> Vec<HostAction> {
        services.limiter.success(self.client_fingerprint);
        let token = services.resume.issue(ResumeGrant {
            device: self.client_fingerprint,
            account: account.name.clone(),
            role: account.role,
            signed_in_at,
        });
        self.state = SessionState::SignedIn;
        self.role = account.role;
        self.account = account.name.clone();
        self.owns_input = self.input_on_sign_in && matches!(account.role, Role::Owner | Role::Controller);
        self.resume_token = Some(token.clone());
        self.signed_in_at = Some(signed_in_at);
        let result = SignInResult {
            success: true,
            role: account.role as i32,
            message: String::new(),
            retry_after_seconds: 0,
            account_name: account.name.clone(),
            resume_token: token,
            mac_addresses: self.info.mac_addresses.clone(),
            failure: SignInFailure::Unspecified as i32,
        };
        vec![
            HostAction::Send(Body::SignInResult(result)),
            HostAction::Send(Body::InputOwnership(InputOwnership { owns_input: self.owns_input })),
            HostAction::SignedIn { role: account.role, account: account.name, kind },
        ]
    }

    fn reject(
        &mut self,
        kind: SignInKind,
        (failure, reason): Rejection,
        counts_toward_limit: bool,
        services: &mut SignInServices<'_>,
    ) -> Vec<HostAction> {
        if counts_toward_limit {
            services.limiter.failure(self.client_fingerprint, self.client_address, services.now);
        }
        let retry_after_seconds = services
            .limiter
            .locked(self.client_fingerprint, self.client_address, services.now)
            .map_or(0, |remaining| remaining.as_secs().max(1) as u32);
        let result = SignInResult {
            success: false,
            message: reason.clone(),
            retry_after_seconds,
            failure: failure as i32,
            ..Default::default()
        };
        vec![HostAction::Send(Body::SignInResult(result)), HostAction::SignInFailed { kind, failure, reason }]
    }

    fn signed_in(&mut self, body: Body) -> Vec<HostAction> {
        match body {
            Body::DisplayRequest(request) => vec![HostAction::DisplayRequest(request)],
            Body::StreamSettings(settings) => vec![HostAction::StreamSettings(settings)],
            Body::InputOwnership(ownership) => self.input_ownership(ownership.owns_input),
            Body::SecureAttention(_) if self.may_control() => vec![HostAction::SecureAttention],
            Body::FocusLockKeys(keys) if self.may_control() => vec![HostAction::FocusLockKeys(keys)],
            Body::FrameTimes(times) => vec![HostAction::FrameTimes(times)],
            Body::VideoPause(pause) => vec![HostAction::VideoPause(pause)],
            Body::RemoveAccess(_) => vec![HostAction::RemoveAccess],
            Body::LogRequest(_) if self.role == Role::Owner => vec![HostAction::SendLogs],
            Body::LogRequest(_) => vec![HostAction::Send(Body::Error(ErrorReport {
                code: ErrorCode::NotPermitted as i32,
                message: "only owners can read the host's logs".into(),
                update_side: String::new(),
                displays: Vec::new(),
            }))],
            Body::Microphone(state) if !state.on || self.may_control() => vec![HostAction::Microphone(state.on)],
            Body::Microphone(_) => vec![HostAction::Send(Body::Error(ErrorReport {
                code: ErrorCode::NotPermitted as i32,
                message: "the microphone needs a session that owns input".into(),
                update_side: String::new(),
                displays: Vec::new(),
            }))],
            Body::GamepadArrived(arrived) if arrived.index >= MAX_GAMEPADS => {
                vec![invalid("controller indexes run from 0 to 3")]
            }
            Body::GamepadRemoved(removed) if removed.index >= MAX_GAMEPADS => {
                vec![invalid("controller indexes run from 0 to 3")]
            }
            Body::GamepadArrived(arrived) if !self.info.gamepad_input => {
                vec![HostAction::Send(Body::GamepadStatus(GamepadStatus {
                    index: arrived.index,
                    attached: false,
                    emulated: GamepadKind::Generic as i32,
                    message: "this host does not create game controllers".into(),
                }))]
            }
            Body::GamepadArrived(arrived) if self.may_control() => vec![HostAction::GamepadArrived(arrived)],
            Body::GamepadRemoved(removed) if self.may_control() => vec![HostAction::GamepadRemoved(removed.index)],
            Body::GamepadArrived(_) | Body::GamepadRemoved(_) => vec![HostAction::Send(Body::Error(ErrorReport {
                code: ErrorCode::NotPermitted as i32,
                message: "game controllers need a session that owns input".into(),
                update_side: String::new(),
                displays: Vec::new(),
            }))],
            Body::ConsoleSignIn(_) if !self.info.console_sign_in => {
                vec![HostAction::Send(Body::Error(ErrorReport {
                    code: ErrorCode::NotPermitted as i32,
                    message: "this host does not sign in accounts at its sign-in screen".into(),
                    update_side: String::new(),
                    displays: Vec::new(),
                }))]
            }
            Body::ConsoleSignIn(request) if self.may_control() => vec![HostAction::ConsoleSignIn(request)],
            Body::ConsoleSignIn(_) => vec![HostAction::Send(Body::Error(ErrorReport {
                code: ErrorCode::NotPermitted as i32,
                message: "signing in at the host's sign-in screen needs a session that owns input".into(),
                update_side: String::new(),
                displays: Vec::new(),
            }))],
            Body::SecureAttention(_) | Body::FocusLockKeys(_) => vec![HostAction::Send(Body::Error(ErrorReport {
                code: ErrorCode::NotPermitted as i32,
                message: "this session does not own input".into(),
                update_side: String::new(),
                displays: Vec::new(),
            }))],
            _ => vec![invalid("unexpected control message")],
        }
    }

    fn input_ownership(&mut self, wanted: bool) -> Vec<HostAction> {
        let allowed = wanted && matches!(self.role, Role::Owner | Role::Controller);
        let released = self.owns_input && !allowed;
        self.owns_input = allowed;
        let mut actions = vec![HostAction::Send(Body::InputOwnership(InputOwnership { owns_input: allowed }))];
        if released {
            actions.push(HostAction::InputReleased);
        }
        actions
    }
}

/// Why a sign-in failed, and the message for the client and the audit log.
type Rejection = (SignInFailure, String);

fn invalid(message: &str) -> HostAction {
    HostAction::Send(Body::Error(ErrorReport {
        code: ErrorCode::InvalidMessage as i32,
        message: message.to_string(),
        update_side: String::new(),
        displays: Vec::new(),
    }))
}
