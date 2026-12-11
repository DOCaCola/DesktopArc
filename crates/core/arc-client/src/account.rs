// SPDX-License-Identifier: MPL-2.0

//! The client's account on a broker, design document 19.
//!
//! [`BrokerEnrollment`] adds this device to an account with a user code that
//! the user approves in a browser. [`BrokerAccount`] keeps the broker link
//! open while the app runs, reports the account's hosts with their presence,
//! and opens brokered sessions, whose signals travel over the link and
//! whose transports use the relays the broker hands out.

use std::collections::{BTreeMap, HashMap};
use std::path::Path;
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::Duration;

use anyhow::Context;
use arc_broker_link::enroll::{self, Device};
use arc_broker_link::{BrokerAddress, Link, LinkEvent, LinkSettings};
use arc_broker_proto::{
    ConnectFailure, ConnectionMode, DeviceRole, FromBroker, HostEntry, Relays, SessionId, ToBroker,
};
use arc_identity::{DeviceKey, Fingerprint};
use arc_session::signaling::Signal;
use arc_transport::{CandidatePolicy, IceServer};
use data_encoding::BASE64;
use tokio::sync::{mpsc, oneshot};

use crate::signaling::{Signaling, host_key_changed};
use crate::worker::SessionEnded;
use crate::{ClientError, HostPlatform, SessionEnd};

/// How long a client waits for the broker's answer to `connect`.
const CONNECT_TIMEOUT: Duration = Duration::from_secs(15);

/// The platform name devices report to the broker.
fn platform() -> &'static str {
    if cfg!(target_os = "macos") { "macos" } else { "windows" }
}

fn broker_error(error: impl std::fmt::Display) -> ClientError {
    ClientError::Broker { message: error.to_string() }
}

fn runtime() -> Result<tokio::runtime::Runtime, ClientError> {
    tokio::runtime::Builder::new_multi_thread().worker_threads(1).enable_all().build().map_err(broker_error)
}

/// The candidates a brokered session uses, Settings > Network.
#[derive(Clone, Copy, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum BrokerConnectionMode {
    Automatic,
    DirectOnly,
    RelayOnly,
}

impl BrokerConnectionMode {
    fn protocol(self) -> ConnectionMode {
        match self {
            BrokerConnectionMode::Automatic => ConnectionMode::Automatic,
            BrokerConnectionMode::DirectOnly => ConnectionMode::DirectOnly,
            BrokerConnectionMode::RelayOnly => ConnectionMode::RelayOnly,
        }
    }

    fn candidate_policy(self) -> CandidatePolicy {
        match self {
            BrokerConnectionMode::Automatic => CandidatePolicy::All,
            BrokerConnectionMode::DirectOnly => CandidatePolicy::DirectOnly,
            BrokerConnectionMode::RelayOnly => CandidatePolicy::RelayOnly,
        }
    }
}

#[derive(Clone, Debug, uniffi::Record)]
pub struct BrokerSettings {
    /// Such as `https://broker.example.com`, with `#sha256=<hex>` for a
    /// self-signed certificate.
    pub broker_url: String,
    /// HTTP proxy such as `http://proxy.example.com:8080` for the broker and
    /// for TURN over TCP and TLS. The app passes the system's proxy when the
    /// user set none.
    pub proxy: Option<String>,
    /// File with this device's private key, created on first use.
    pub key_path: String,
    pub device_name: String,
    pub connection_mode: BrokerConnectionMode,
}

impl BrokerSettings {
    fn address(&self) -> Result<BrokerAddress, ClientError> {
        BrokerAddress::parse(self.broker_url.trim()).map_err(broker_error)
    }

    fn key(&self) -> Result<Arc<dyn DeviceKey>, ClientError> {
        let key = crate::key::load_or_create(Path::new(&self.key_path))
            .map_err(|error| ClientError::DeviceKey { message: format!("{error:#}") })?;
        Ok(Arc::new(key))
    }
}

#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct AccountInfo {
    pub device_id: String,
    pub email: String,
    pub display_name: String,
}

/// The code the user approves on the broker's page.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct EnrollmentCode {
    /// Such as `WDJB-MJHT`.
    pub user_code: String,
    pub verification_uri: String,
    /// The verification page with the code, for the QR code and the browser button.
    pub verification_uri_complete: String,
    /// Seconds until the code expires.
    pub expires_in: u32,
}

#[uniffi::export(with_foreign)]
pub trait EnrollmentDelegate: Send + Sync {
    fn on_code(&self, code: EnrollmentCode);
    fn on_enrolled(&self, account: AccountInfo);
    fn on_failed(&self, message: String);
}

/// Adds this device to an account. Releasing the object cancels the enrollment.
#[derive(uniffi::Object)]
pub struct BrokerEnrollment {
    _runtime: tokio::runtime::Runtime,
}

#[uniffi::export]
impl BrokerEnrollment {
    /// Asks the broker for a user code and waits for the user's approval.
    /// The code and the outcome arrive at the delegate.
    #[uniffi::constructor]
    pub fn start(
        settings: BrokerSettings,
        delegate: Arc<dyn EnrollmentDelegate>,
    ) -> Result<Arc<BrokerEnrollment>, ClientError> {
        let address = settings.address()?;
        let device = Device {
            key: settings.key()?,
            role: DeviceRole::Client,
            name: settings.device_name.clone(),
            platform: platform().to_string(),
        };
        let runtime = runtime()?;
        runtime.spawn(async move {
            let show_code = |authorization: &arc_broker_proto::enroll::AuthorizeResponse| {
                delegate.on_code(EnrollmentCode {
                    user_code: authorization.user_code.clone(),
                    verification_uri: authorization.verification_uri.clone(),
                    verification_uri_complete: authorization.verification_uri_complete.clone(),
                    expires_in: authorization.expires_in,
                })
            };
            match enroll::with_device_code(&address, settings.proxy.as_deref(), &device, show_code).await {
                Ok(enrolled) => delegate.on_enrolled(AccountInfo {
                    device_id: enrolled.device_id,
                    email: enrolled.account.email,
                    display_name: enrolled.account.display_name,
                }),
                Err(error) => delegate.on_failed(error.to_string()),
            }
        });
        Ok(Arc::new(BrokerEnrollment { _runtime: runtime }))
    }
}

#[derive(Clone, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum AccountStatus {
    /// The link connects, or connects again after the network changed.
    Connecting,
    Connected {
        account: AccountInfo,
    },
    /// The broker no longer knows this device, because it was removed from
    /// the account. The app signs out.
    Removed,
}

/// A host of the account with its presence.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct AccountHost {
    pub device_id: String,
    pub name: String,
    /// Nil for a platform this version does not know.
    pub platform: Option<HostPlatform>,
    /// Hex fingerprint of the host's key, which matches the fingerprint of
    /// the same host found nearby or added by address.
    pub fingerprint: String,
    pub fingerprint_display: String,
    /// Short ID of the host's key, which matches the `id` of the host found nearby.
    pub short_id: String,
    pub online: bool,
    /// Unix seconds when an offline host was last connected to the broker.
    pub last_seen: Option<u64>,
    /// The names of the people in the host's session, empty when the host keeps them to itself.
    pub users: Vec<String>,
    pub user_count: u32,
}

#[uniffi::export(with_foreign)]
pub trait AccountDelegate: Send + Sync {
    fn on_status(&self, status: AccountStatus);
    /// Every host of the account, after each change.
    fn on_hosts(&self, hosts: Vec<AccountHost>);
}

fn host_key(entry: &HostEntry) -> anyhow::Result<arc_identity::VerifyingKey> {
    let point = BASE64.decode(entry.key.as_bytes()).context("the host's key is not base64")?;
    Ok(arc_identity::decode_public_key(&point)?)
}

fn account_host(entry: &HostEntry) -> Option<AccountHost> {
    let fingerprint = Fingerprint::of(&host_key(entry).ok()?);
    Some(AccountHost {
        device_id: entry.device_id.clone(),
        name: entry.name.clone(),
        platform: match entry.platform.as_str() {
            "macos" => Some(HostPlatform::Mac),
            "windows" => Some(HostPlatform::Windows),
            _ => None,
        },
        fingerprint: fingerprint.to_hex(),
        fingerprint_display: fingerprint.display_groups(),
        short_id: fingerprint.short_id(),
        online: entry.online,
        last_seen: entry.last_seen,
        users: entry.users.clone(),
        user_count: entry.user_count,
    })
}

#[derive(Default)]
struct AccountState {
    hosts: BTreeMap<String, HostEntry>,
    /// The incoming signals of each running session.
    sessions: HashMap<SessionId, crossbeam_channel::Sender<Signal>>,
    /// `connect` requests that wait for `session` or `connect_failed`.
    pending: HashMap<u32, oneshot::Sender<FromBroker>>,
    next_request: u32,
}

fn lock<T>(mutex: &Mutex<T>) -> MutexGuard<'_, T> {
    mutex.lock().expect("an account operation panicked")
}

/// The STUN and TURN servers and the candidates of a brokered session.
pub(crate) struct SessionIce {
    pub servers: Vec<IceServer>,
    pub policy: CandidatePolicy,
    pub proxy: Option<String>,
}

/// The Settings > Network choices of the account.
struct AccountNetwork {
    mode: BrokerConnectionMode,
    proxy: Option<String>,
}

/// What a link needs besides the proxy, kept for the link that replaces it.
struct LinkIdentity {
    address: BrokerAddress,
    key: Arc<dyn DeviceKey>,
    name: String,
}

/// What sessions share with the account. Sessions keep it alive, so a
/// session outlives the account object the app releases.
pub(crate) struct AccountShared {
    /// Replaced when the proxy changes. Dropping a link closes its connection.
    link: Arc<Mutex<Link>>,
    state: Arc<Mutex<AccountState>>,
    network: Mutex<AccountNetwork>,
    identity: LinkIdentity,
    delegate: Arc<dyn AccountDelegate>,
    runtime: tokio::runtime::Runtime,
}

/// Starts a link and the task that hands its events to the account and its delegate.
fn start_link(
    runtime: &tokio::runtime::Runtime,
    identity: &LinkIdentity,
    proxy: Option<String>,
    state: &Arc<Mutex<AccountState>>,
    delegate: &Arc<dyn AccountDelegate>,
) -> Link {
    let settings = LinkSettings {
        address: identity.address.clone(),
        proxy,
        key: identity.key.clone(),
        name: identity.name.clone(),
        platform: platform().to_string(),
    };
    let resume_state = state.clone();
    let resume_ids = move || lock(&resume_state).sessions.keys().cloned().collect();
    let (link, events) = Link::start(runtime.handle(), settings, resume_ids);
    delegate.on_status(AccountStatus::Connecting);
    runtime.spawn(dispatch(events, state.clone(), delegate.clone()));
    link
}

impl AccountShared {
    /// Asks the broker for a session with `host` and returns its signaling
    /// and its ICE settings.
    pub(crate) async fn open_session(
        &self,
        host: &str,
        pinned: Option<Fingerprint>,
    ) -> anyhow::Result<(Signaling, SessionIce)> {
        let failed = |end, message: String| SessionEnded { end, message };
        let entry = lock(&self.state)
            .hosts
            .get(host)
            .cloned()
            .ok_or_else(|| failed(SessionEnd::Failed, "the host is no longer in the account".into()))?;
        let host_key = host_key(&entry)?;
        let presented = Fingerprint::of(&host_key);
        if let Some(pinned) = pinned.filter(|pinned| *pinned != presented) {
            return Err(host_key_changed(pinned, presented).into());
        }

        let (answer_tx, answer) = oneshot::channel();
        let request_id = {
            let mut state = lock(&self.state);
            state.next_request += 1;
            let request_id = state.next_request;
            state.pending.insert(request_id, answer_tx);
            request_id
        };
        let (mode, proxy) = {
            let network = lock(&self.network);
            (network.mode, network.proxy.clone())
        };
        lock(&self.link).send(ToBroker::Connect { request_id, host: host.to_string(), mode: mode.protocol() });
        let answer = tokio::time::timeout(CONNECT_TIMEOUT, answer).await;
        lock(&self.state).pending.remove(&request_id);
        let unreachable = || failed(SessionEnd::HostUnreachable, "the broker did not answer".into());
        let (session_id, relays) = match answer.map_err(|_| unreachable())?.map_err(|_| unreachable())? {
            FromBroker::Session { session_id, relays, .. } => (session_id, relays),
            FromBroker::ConnectFailed { reason, retry_after, update_side, .. } => {
                let (end, message) = match (reason, update_side) {
                    (ConnectFailure::Offline, _) => (SessionEnd::HostUnreachable, "the host is offline".to_string()),
                    (ConnectFailure::UnknownHost, _) => {
                        (SessionEnd::Failed, "the account has no host with this ID".to_string())
                    }
                    (ConnectFailure::RateLimited, _) => (
                        SessionEnd::Failed,
                        format!("too many connection attempts, try again in {} seconds", retry_after.unwrap_or(60)),
                    ),
                    (ConnectFailure::Version, Some(DeviceRole::Host)) => {
                        (SessionEnd::HostOutdated, "the host needs an update".to_string())
                    }
                    (ConnectFailure::Version, _) => {
                        (SessionEnd::ClientOutdated, "this Mac needs an update".to_string())
                    }
                };
                return Err(failed(end, message).into());
            }
            other => anyhow::bail!("the broker answered connect with {other:?}"),
        };
        tracing::info!(session = session_id, host, "brokered session started");

        let (incoming_tx, incoming) = crossbeam_channel::unbounded();
        lock(&self.state).sessions.insert(session_id.clone(), incoming_tx);
        let (outgoing, mut outgoing_rx) = mpsc::unbounded_channel::<Signal>();
        let link = self.link.clone();
        let state = self.state.clone();
        let task = self.runtime.spawn(async move {
            while let Some(signal) = outgoing_rx.recv().await {
                let bye = matches!(signal, Signal::Bye { .. });
                let signal = serde_json::to_value(&signal).expect("signals serialize");
                lock(&link).send(ToBroker::Signal { session_id: session_id.clone(), signal });
                if bye {
                    break;
                }
            }
            lock(&state).sessions.remove(&session_id);
        });
        let ice = SessionIce { servers: ice_servers(&relays), policy: mode.candidate_policy(), proxy };
        Ok((Signaling::new(host_key, incoming, outgoing, task, true), ice))
    }
}

fn ice_servers(relays: &Relays) -> Vec<IceServer> {
    relays
        .urls
        .iter()
        .map(|url| IceServer {
            url: url.clone(),
            username: relays.username.clone(),
            credential: relays.credential.clone(),
        })
        .collect()
}

/// This device's connection to its account. Releasing the object closes
/// the link once no brokered session uses it.
#[derive(uniffi::Object)]
pub struct BrokerAccount {
    pub(crate) shared: Arc<AccountShared>,
}

#[uniffi::export]
impl BrokerAccount {
    /// Opens the link to the broker. Status changes and the account's hosts
    /// arrive at the delegate.
    #[uniffi::constructor]
    pub fn connect(
        settings: BrokerSettings,
        delegate: Arc<dyn AccountDelegate>,
    ) -> Result<Arc<BrokerAccount>, ClientError> {
        let identity = LinkIdentity { address: settings.address()?, key: settings.key()?, name: settings.device_name };
        let runtime = runtime()?;
        let state = Arc::new(Mutex::new(AccountState::default()));
        let link = start_link(&runtime, &identity, settings.proxy.clone(), &state, &delegate);
        let shared = AccountShared {
            link: Arc::new(Mutex::new(link)),
            state,
            network: Mutex::new(AccountNetwork { mode: settings.connection_mode, proxy: settings.proxy }),
            identity,
            delegate,
            runtime,
        };
        Ok(Arc::new(BrokerAccount { shared: Arc::new(shared) }))
    }

    /// Applies the Settings > Network choices. The connection mode applies
    /// to the next sessions. A new proxy replaces the link, and running
    /// sessions resume through the new connection.
    pub fn set_network(&self, connection_mode: BrokerConnectionMode, proxy: Option<String>) {
        let shared = &self.shared;
        let mut network = lock(&shared.network);
        network.mode = connection_mode;
        if network.proxy != proxy {
            network.proxy = proxy.clone();
            *lock(&shared.link) = start_link(&shared.runtime, &shared.identity, proxy, &shared.state, &shared.delegate);
        }
    }

    /// Removes this device from the account. The app releases the object
    /// once the status turns to `Removed`, which the broker confirms by
    /// closing the link.
    pub fn sign_out(&self) {
        lock(&self.shared.link).send(ToBroker::Leave);
    }
}

/// Takes the link's events until the link stops.
async fn dispatch(
    mut events: mpsc::UnboundedReceiver<LinkEvent>,
    state: Arc<Mutex<AccountState>>,
    delegate: Arc<dyn AccountDelegate>,
) {
    while let Some(event) = events.recv().await {
        match event {
            LinkEvent::Welcome { device_id, account, .. } => {
                let account = AccountInfo { device_id, email: account.email, display_name: account.display_name };
                delegate.on_status(AccountStatus::Connected { account });
            }
            LinkEvent::Disconnected => delegate.on_status(AccountStatus::Connecting),
            LinkEvent::UnknownDevice => delegate.on_status(AccountStatus::Removed),
            LinkEvent::Message(message) => {
                if let Some(hosts) = handle(&state, message) {
                    delegate.on_hosts(hosts);
                }
            }
        }
    }
}

/// Applies a broker message to the account. Returns the host list when it changed.
fn handle(state: &Mutex<AccountState>, message: FromBroker) -> Option<Vec<AccountHost>> {
    let mut state = lock(state);
    match message {
        FromBroker::Hosts { hosts } => {
            state.hosts = hosts.into_iter().map(|host| (host.device_id.clone(), host)).collect();
        }
        FromBroker::HostChanged { host } => {
            state.hosts.insert(host.device_id.clone(), host);
        }
        FromBroker::HostRemoved { device_id } => {
            state.hosts.remove(&device_id);
        }
        FromBroker::Session { request_id, .. } | FromBroker::ConnectFailed { request_id, .. } => {
            if let Some(waiting) = state.pending.remove(&request_id) {
                waiting.send(message).ok();
            }
            return None;
        }
        FromBroker::Signal { session_id, signal } => {
            match (state.sessions.get(&session_id), serde_json::from_value::<Signal>(signal)) {
                (Some(session), Ok(signal)) => {
                    session.send(signal).ok();
                }
                (Some(_), Err(error)) => tracing::warn!(%error, "a signal from the broker does not parse"),
                (None, _) => tracing::debug!(session = session_id, "a signal for an ended session"),
            }
            return None;
        }
        FromBroker::SessionEnded { session_id } => {
            // Dropping the sender tells the session that its signaling closed.
            state.sessions.remove(&session_id);
            return None;
        }
        other => {
            tracing::warn!(?other, "unexpected message from the broker");
            return None;
        }
    }
    let hosts = state.hosts.values().filter_map(account_host).collect();
    Some(hosts)
}
