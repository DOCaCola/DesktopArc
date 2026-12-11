// SPDX-License-Identifier: MPL-2.0

//! The host's broker connection, design document 19.
//!
//! An enrolled host keeps a link to the broker while the service runs. Each
//! `incoming` from the broker becomes a session that waits for the client's
//! hello and offer, checks that the hello carries the key the broker named,
//! and then reaches the host loop as an [`IncomingConnection`], the same way
//! a direct-mode connection does. The host reports its participants as
//! presence, and enrollment or leaving the account restarts the link with
//! the new settings.

use std::collections::{HashMap, HashSet};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use arc_broker_link::{BrokerAddress, Link, LinkEvent, LinkSettings};
use arc_broker_proto::{ClientEntry, ConnectionMode, FromBroker, Relays, SessionId, ToBroker};
use arc_identity::DeviceKey;
use arc_session::signaling::{ByeReason, Signal};
use arc_transport::{CandidatePolicy, IceServer};
use tokio::sync::mpsc;
use tokio::time::timeout;

use crate::config::HostConfig;
use crate::connection::{IceSettings, IncomingConnection, Origin};
use crate::paths::Paths;

/// Time for each of the client's first two signals, which travel through the broker.
const HANDSHAKE_TIMEOUT: Duration = Duration::from_secs(20);

pub const PLATFORM: &str = "windows";

enum Command {
    /// The names of the people in the session, empty when it ended.
    Presence(Vec<String>),
    /// The broker settings in host.toml changed.
    Reconfigure,
}

/// Lets the host loop and enrollment talk to the broker connection.
#[derive(Clone)]
pub struct BrokerHandle {
    commands: mpsc::UnboundedSender<Command>,
}

impl BrokerHandle {
    pub fn presence(&self, names: Vec<String>) {
        let _ = self.commands.send(Command::Presence(names));
    }

    /// Reads the broker settings again and connects with them.
    pub fn reconfigure(&self) {
        let _ = self.commands.send(Command::Reconfigure);
    }
}

/// What the broker connection needs from the host.
pub struct BrokerHost {
    pub paths: Paths,
    pub key: Arc<dyn DeviceKey>,
    pub device_name: String,
    pub connections: crossbeam_channel::Sender<IncomingConnection>,
}

pub fn start(runtime: &tokio::runtime::Handle, host: BrokerHost) -> BrokerHandle {
    let (commands, receiver) = mpsc::unbounded_channel();
    runtime.spawn(supervise(runtime.clone(), host, receiver));
    BrokerHandle { commands }
}

/// The broker settings of host.toml.
struct Settings {
    address: BrokerAddress,
    proxy: Option<String>,
    mode: ConnectionMode,
    presence_names: bool,
    port_mapping: bool,
}

impl Settings {
    /// `None` when the host has no account.
    fn load(paths: &Paths) -> anyhow::Result<Option<Settings>> {
        let config = HostConfig::load(&paths.config)?;
        if config.broker_url.is_empty() {
            return Ok(None);
        }
        Ok(Some(Settings {
            address: BrokerAddress::parse(&config.broker_url)?,
            proxy: crate::proxy::for_broker(&config),
            mode: config.connection_mode,
            presence_names: config.presence_names,
            port_mapping: config.port_mapping,
        }))
    }
}

/// The link with the host's brokered sessions.
struct Connected {
    settings: Settings,
    link: Link,
    events: mpsc::UnboundedReceiver<LinkEvent>,
    /// Signals from the broker for each running session.
    sessions: HashMap<SessionId, mpsc::UnboundedSender<Signal>>,
    /// The running sessions' IDs, which the link resumes after reconnecting.
    running: Arc<Mutex<HashSet<SessionId>>>,
}

async fn supervise(runtime: tokio::runtime::Handle, host: BrokerHost, mut commands: mpsc::UnboundedReceiver<Command>) {
    // Signals from the sessions to the broker, and sessions that ended.
    let (signals_tx, mut signals_rx) = mpsc::unbounded_channel::<(SessionId, Signal)>();
    let (ended_tx, mut ended_rx) = mpsc::unbounded_channel::<SessionId>();
    let mut presence = Vec::new();
    let mut connected = connect(&runtime, &host).await;
    loop {
        tokio::select! {
            command = commands.recv() => match command {
                None => return,
                Some(Command::Presence(names)) => {
                    presence = names;
                    if let Some(connected) = &connected {
                        send_presence(connected, &presence);
                    }
                }
                Some(Command::Reconfigure) => connected = connect(&runtime, &host).await,
            },
            event = next_event(&mut connected) => match event {
                Some(event) => {
                    let connected = connected.as_mut().expect("events come only from a link");
                    handle_event(connected, &host, event, &presence, &signals_tx, &ended_tx);
                }
                // The link stopped after the broker no longer knew the host.
                None => connected = None,
            },
            Some((session_id, signal)) = signals_rx.recv() => {
                if let Some(connected) = &connected {
                    let signal = serde_json::from_str(&signal.to_json()).expect("signals are JSON objects");
                    connected.link.send(ToBroker::Signal { session_id, signal });
                }
            }
            Some(session_id) = ended_rx.recv() => {
                if let Some(connected) = &mut connected {
                    connected.sessions.remove(&session_id);
                    connected.running.lock().expect("the session list is never poisoned").remove(&session_id);
                }
            }
        }
    }
}

/// Starts the link when the host has an account. Brokered sessions of an
/// earlier link end, because their signals no longer have a way to the client.
async fn connect(runtime: &tokio::runtime::Handle, host: &BrokerHost) -> Option<Connected> {
    let paths = host.paths.clone();
    // The proxy lookup can wait for automatic detection.
    let loaded = tokio::task::spawn_blocking(move || Settings::load(&paths))
        .await
        .unwrap_or_else(|error| Err(anyhow::anyhow!("the settings lookup failed: {error}")));
    let settings = match loaded {
        Ok(Some(settings)) => settings,
        Ok(None) => {
            tracing::info!("no broker account");
            return None;
        }
        Err(error) => {
            tracing::warn!("the broker settings are invalid: {error:#}");
            return None;
        }
    };
    let running = Arc::new(Mutex::new(HashSet::new()));
    let resume = running.clone();
    let (link, events) = Link::start(
        runtime,
        LinkSettings {
            address: settings.address.clone(),
            proxy: settings.proxy.clone(),
            key: host.key.clone(),
            name: host.device_name.clone(),
            platform: PLATFORM.into(),
        },
        move || resume.lock().expect("the session list is never poisoned").iter().cloned().collect(),
    );
    tracing::info!(broker = settings.address.origin(), "connecting to the broker");
    Some(Connected { settings, link, events, sessions: HashMap::new(), running })
}

async fn next_event(connected: &mut Option<Connected>) -> Option<LinkEvent> {
    match connected {
        Some(connected) => connected.events.recv().await,
        None => std::future::pending().await,
    }
}

fn handle_event(
    connected: &mut Connected,
    host: &BrokerHost,
    event: LinkEvent,
    presence: &[String],
    signals: &mpsc::UnboundedSender<(SessionId, Signal)>,
    ended: &mpsc::UnboundedSender<SessionId>,
) {
    match event {
        LinkEvent::Welcome { account, .. } => {
            tracing::info!(account = account.email, "the broker accepted this host");
            send_presence(connected, presence);
        }
        LinkEvent::Disconnected => {}
        LinkEvent::UnknownDevice => {
            tracing::warn!("the broker no longer knows this host, enroll it again");
        }
        LinkEvent::Message(FromBroker::Incoming { session_id, client, mode, relays }) => {
            let settings = &connected.settings;
            let Some(ice) = ice_settings(settings.mode, mode, &relays, settings.proxy.clone(), settings.port_mapping)
            else {
                tracing::warn!(session = session_id, ?mode, host_mode = ?connected.settings.mode, "the connection modes exclude each other");
                let bye = Signal::Bye {
                    reason: ByeReason::Error,
                    message: "the host allows only relayed connections and the client only direct ones, or the other way round"
                        .into(),
                };
                let _ = signals.send((session_id, bye));
                return;
            };
            tracing::info!(
                session = session_id,
                device = client.name,
                account = client.account_name,
                "incoming brokered session"
            );
            let (to_session, from_broker) = mpsc::unbounded_channel();
            connected.sessions.insert(session_id.clone(), to_session);
            connected.running.lock().expect("the session list is never poisoned").insert(session_id.clone());
            tokio::spawn(run_session(
                session_id,
                client,
                ice,
                from_broker,
                signals.clone(),
                ended.clone(),
                host.connections.clone(),
            ));
        }
        LinkEvent::Message(FromBroker::Signal { session_id, signal }) => {
            let Some(session) = connected.sessions.get(&session_id) else {
                tracing::debug!(session = session_id, "a signal for a session that ended");
                return;
            };
            match Signal::from_json(&signal.to_string()) {
                Ok(signal) => {
                    let _ = session.send(signal);
                }
                Err(error) => tracing::warn!(session = session_id, %error, "a signal that does not parse"),
            }
        }
        LinkEvent::Message(FromBroker::SessionEnded { session_id }) => {
            tracing::info!(session = session_id, "the broker ended the session, the client stayed away");
            connected.sessions.remove(&session_id);
            connected.running.lock().expect("the session list is never poisoned").remove(&session_id);
        }
        LinkEvent::Message(other) => tracing::debug!(?other, "a broker message for clients"),
    }
}

fn send_presence(connected: &Connected, names: &[String]) {
    let users = if connected.settings.presence_names { names.to_vec() } else { Vec::new() };
    connected.link.send(ToBroker::Presence { users, user_count: names.len() as u32 });
}

/// The servers and candidates of a session after the client's and the
/// host's connection modes. `None` when one side allows only relayed
/// candidates and the other only direct ones.
fn ice_settings(
    host: ConnectionMode,
    client: ConnectionMode,
    relays: &Relays,
    proxy: Option<String>,
    port_mapping: bool,
) -> Option<IceSettings> {
    let policy = match (host, client) {
        (ConnectionMode::RelayOnly, ConnectionMode::DirectOnly)
        | (ConnectionMode::DirectOnly, ConnectionMode::RelayOnly) => {
            return None;
        }
        (ConnectionMode::RelayOnly, _) | (_, ConnectionMode::RelayOnly) => CandidatePolicy::RelayOnly,
        (ConnectionMode::DirectOnly, _) | (_, ConnectionMode::DirectOnly) => CandidatePolicy::DirectOnly,
        (ConnectionMode::Automatic, ConnectionMode::Automatic) => CandidatePolicy::All,
    };
    let servers = relays
        .urls
        .iter()
        .map(|url| IceServer {
            url: url.clone(),
            username: relays.username.clone(),
            credential: relays.credential.clone(),
        })
        .collect();
    Some(IceSettings { servers, policy, proxy, port_mapping })
}

/// One brokered session. It waits for the client's hello and offer, hands
/// the connection to the host loop, and then carries signals both ways
/// until either side ends it.
async fn run_session(
    session_id: SessionId,
    client: ClientEntry,
    ice: IceSettings,
    mut from_broker: mpsc::UnboundedReceiver<Signal>,
    to_broker: mpsc::UnboundedSender<(SessionId, Signal)>,
    ended: mpsc::UnboundedSender<SessionId>,
    connections: crossbeam_channel::Sender<IncomingConnection>,
) {
    match handshake(&session_id, &client, &mut from_broker).await {
        Ok((hello, offer)) => {
            let (in_tx, in_rx) = crossbeam_channel::unbounded();
            let (out_tx, mut out_rx) = mpsc::unbounded_channel();
            let connection = IncomingConnection {
                origin: Origin::Broker { session_id: session_id.clone(), account_name: client.account_name.clone() },
                device_key: hello.device_key,
                device_name: hello.device_name,
                protocol_major: hello.protocol_major,
                offer_sdp: offer.sdp,
                offer_signature: offer.signature,
                signals_in: in_rx,
                signals_out: out_tx,
                ice,
            };
            if connections.send(connection).is_ok() {
                pump(&session_id, &mut from_broker, &in_tx, &mut out_rx, &to_broker).await;
            }
        }
        Err(message) => {
            tracing::warn!(session = session_id, "brokered session refused: {message}");
            let _ = to_broker.send((session_id.clone(), Signal::Bye { reason: ByeReason::Error, message }));
        }
    }
    let _ = ended.send(session_id);
}

struct Hello {
    device_key: String,
    device_name: String,
    protocol_major: u32,
}

struct Offer {
    sdp: String,
    signature: String,
}

async fn handshake(
    session_id: &str,
    client: &ClientEntry,
    from_broker: &mut mpsc::UnboundedReceiver<Signal>,
) -> Result<(Hello, Offer), String> {
    let mut next = async || {
        timeout(HANDSHAKE_TIMEOUT, from_broker.recv())
            .await
            .map_err(|_| "the client sent nothing in time".to_string())?
            .ok_or_else(|| "the client left".to_string())
    };
    let Signal::Hello { device_key, device_name, protocol_major } = next().await? else {
        return Err("the first message is not a hello".into());
    };
    if device_key != client.key {
        return Err(format!(
            "the hello carries another key than the broker named for {} in session {session_id}",
            client.name
        ));
    }
    let Signal::Offer { sdp, signature } = next().await? else {
        return Err("the second message is not an offer".into());
    };
    Ok((Hello { device_key, device_name, protocol_major }, Offer { sdp, signature }))
}

/// Carries signals between the broker and the host loop. A bye from the
/// host ends the session after it goes out, and so does the end of either side.
async fn pump(
    session_id: &SessionId,
    from_broker: &mut mpsc::UnboundedReceiver<Signal>,
    to_host_loop: &crossbeam_channel::Sender<Signal>,
    from_host_loop: &mut mpsc::UnboundedReceiver<Signal>,
    to_broker: &mpsc::UnboundedSender<(SessionId, Signal)>,
) {
    loop {
        tokio::select! {
            signal = from_broker.recv() => {
                let Some(signal) = signal else { return };
                let bye = matches!(signal, Signal::Bye { .. });
                if to_host_loop.send(signal).is_err() || bye {
                    return;
                }
            }
            signal = from_host_loop.recv() => {
                let Some(signal) = signal else { return };
                let bye = matches!(signal, Signal::Bye { .. });
                let _ = to_broker.send((session_id.clone(), signal));
                if bye {
                    return;
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn relays() -> Relays {
        Relays {
            urls: vec!["stun:turn.example.com:3478".into(), "turn:turn.example.com:3478?transport=udp".into()],
            username: "1700000000:device".into(),
            credential: "secret".into(),
            expires: 1_700_000_000,
        }
    }

    #[test]
    fn connection_modes_combine() {
        use ConnectionMode::*;
        let policy = |host, client| ice_settings(host, client, &relays(), None, true).map(|ice| ice.policy);
        assert_eq!(policy(Automatic, Automatic), Some(CandidatePolicy::All));
        assert_eq!(policy(Automatic, DirectOnly), Some(CandidatePolicy::DirectOnly));
        assert_eq!(policy(RelayOnly, Automatic), Some(CandidatePolicy::RelayOnly));
        assert_eq!(policy(RelayOnly, RelayOnly), Some(CandidatePolicy::RelayOnly));
        assert_eq!(policy(RelayOnly, DirectOnly), None);
        assert_eq!(policy(DirectOnly, RelayOnly), None);

        let ice = ice_settings(Automatic, Automatic, &relays(), None, true).unwrap();
        assert_eq!(ice.servers.len(), 2);
        assert_eq!(ice.servers[1].username, "1700000000:device");
    }
}
