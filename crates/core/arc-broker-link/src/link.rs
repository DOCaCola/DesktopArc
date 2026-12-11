// SPDX-License-Identifier: MPL-2.0

//! The WebSocket every enrolled device keeps to the broker, design document 19.
//!
//! The link answers the broker's challenge with the device key, reports
//! the welcome, and sends `resume` with the device's running sessions before
//! anything else. Messages the owner sends while the link is down wait in
//! its queue. A ping every 25 seconds keeps the connection open through
//! NATs and detects a dead one, and the link connects again with backoff
//! from 1 to 60 seconds.

use std::sync::Arc;
use std::time::Duration;

use arc_broker_proto::{Account, CONNECT_PATH, DeviceId, FromBroker, Relays, SessionId, ToBroker};
use arc_identity::DeviceKey;
use data_encoding::BASE64;
use futures_util::{SinkExt, StreamExt};
use tokio::sync::mpsc;
use tokio::task::JoinHandle;
use tokio::time::{Instant, MissedTickBehavior, timeout};
use tokio_tungstenite::WebSocketStream;
use tokio_tungstenite::tungstenite::Message;

use crate::connect::BrokerStream;
use crate::{BrokerAddress, BrokerError, connect};

const PING_INTERVAL: Duration = Duration::from_secs(25);
/// A connection without any message from the broker for this long is dead.
const SILENCE_LIMIT: Duration = Duration::from_secs(60);
const MIN_BACKOFF: Duration = Duration::from_secs(1);
const MAX_BACKOFF: Duration = Duration::from_secs(60);
/// Time for the connection with the WebSocket upgrade, and for each message of the authentication.
const STEP_TIMEOUT: Duration = Duration::from_secs(10);

pub struct LinkSettings {
    pub address: BrokerAddress,
    /// HTTP proxy URL, such as http://proxy.example.com:3128.
    pub proxy: Option<String>,
    pub key: Arc<dyn DeviceKey>,
    pub name: String,
    pub platform: String,
}

#[derive(Debug)]
pub enum LinkEvent {
    /// The broker accepted the device. Comes again after every reconnection.
    Welcome { device_id: DeviceId, account: Account, relays: Relays },
    /// Any later message from the broker.
    Message(FromBroker),
    /// The connection dropped. The link connects again on its own.
    Disconnected,
    /// No device record has the key, so the device has to enroll again. The link stops.
    UnknownDevice,
}

/// A running link. Dropping it closes the connection.
pub struct Link {
    outgoing: mpsc::UnboundedSender<ToBroker>,
    task: JoinHandle<()>,
}

impl Link {
    /// Starts the link on the runtime. `resume_ids` lists the device's running
    /// sessions for the `resume` after each welcome.
    pub fn start(
        runtime: &tokio::runtime::Handle,
        settings: LinkSettings,
        resume_ids: impl Fn() -> Vec<SessionId> + Send + Sync + 'static,
    ) -> (Link, mpsc::UnboundedReceiver<LinkEvent>) {
        let (outgoing, queue) = mpsc::unbounded_channel();
        let (events, receiver) = mpsc::unbounded_channel();
        let task = runtime.spawn(run(settings, resume_ids, queue, events));
        (Link { outgoing, task }, receiver)
    }

    pub fn send(&self, message: ToBroker) {
        let _ = self.outgoing.send(message);
    }
}

impl Drop for Link {
    fn drop(&mut self) {
        self.task.abort();
    }
}

enum Outcome {
    /// The owner dropped the link.
    Stopped,
    UnknownDevice,
}

async fn run(
    settings: LinkSettings,
    resume_ids: impl Fn() -> Vec<SessionId>,
    mut queue: mpsc::UnboundedReceiver<ToBroker>,
    events: mpsc::UnboundedSender<LinkEvent>,
) {
    let mut backoff = MIN_BACKOFF;
    // A message taken from the queue whose sending failed, sent first after the next welcome.
    let mut unsent = None;
    loop {
        match connection(&settings, &resume_ids, &mut queue, &events, &mut unsent, &mut backoff).await {
            Ok(Outcome::Stopped) => return,
            Ok(Outcome::UnknownDevice) => {
                tracing::warn!(broker = settings.address.origin(), "the broker does not know this device");
                let _ = events.send(LinkEvent::UnknownDevice);
                return;
            }
            Err(error) => {
                tracing::info!(broker = settings.address.origin(), retry_in = ?backoff, "broker connection lost: {error}");
                if events.send(LinkEvent::Disconnected).is_err() {
                    return;
                }
            }
        }
        tokio::time::sleep(backoff).await;
        backoff = (backoff * 2).min(MAX_BACKOFF);
    }
}

/// One connection from the challenge until it drops.
async fn connection(
    settings: &LinkSettings,
    resume_ids: &impl Fn() -> Vec<SessionId>,
    queue: &mut mpsc::UnboundedReceiver<ToBroker>,
    events: &mpsc::UnboundedSender<LinkEvent>,
    unsent: &mut Option<ToBroker>,
    backoff: &mut Duration,
) -> Result<Outcome, BrokerError> {
    let open = async {
        let stream = connect::open(&settings.address, settings.proxy.as_deref()).await?;
        let url = format!("wss://{}{CONNECT_PATH}", settings.address.authority());
        Ok::<_, BrokerError>(tokio_tungstenite::client_async(url, stream).await?.0)
    };
    let mut socket =
        timeout(STEP_TIMEOUT, open).await.map_err(|_| BrokerError::Timeout("connecting to the broker"))??;

    let FromBroker::Challenge { nonce } = next_message(&mut socket).await? else {
        return Err(BrokerError::Protocol("the broker did not start with a challenge".into()));
    };
    let nonce = BASE64.decode(nonce.as_bytes()).map_err(|_| BrokerError::Protocol("the nonce is not base64".into()))?;
    let signature = arc_identity::sign_broker_challenge(&*settings.key, settings.address.origin(), &nonce)?;
    let authenticate = ToBroker::Authenticate {
        key: BASE64.encode(&arc_identity::encode_public_key(settings.key.verifying_key())),
        name: settings.name.clone(),
        platform: settings.platform.clone(),
        protocol_major: arc_proto::PROTOCOL_MAJOR,
        signature: BASE64.encode(&signature),
    };
    send(&mut socket, &authenticate).await?;
    match next_message(&mut socket).await? {
        FromBroker::Welcome { device_id, account, relays } => {
            tracing::info!(broker = settings.address.origin(), %device_id, "connected to the broker");
            if events.send(LinkEvent::Welcome { device_id, account, relays }).is_err() {
                return Ok(Outcome::Stopped);
            }
        }
        FromBroker::UnknownDevice => return Ok(Outcome::UnknownDevice),
        other => return Err(BrokerError::Protocol(format!("expected a welcome, got {other:?}"))),
    }
    *backoff = MIN_BACKOFF;
    send(&mut socket, &ToBroker::Resume { session_ids: resume_ids() }).await?;
    if let Some(message) = unsent.take() {
        send(&mut socket, &message).await?;
    }

    let (mut sink, mut stream) = socket.split();
    let mut ping = tokio::time::interval(PING_INTERVAL);
    ping.set_missed_tick_behavior(MissedTickBehavior::Delay);
    let mut last_heard = Instant::now();
    loop {
        tokio::select! {
            message = queue.recv() => {
                let Some(message) = message else { return Ok(Outcome::Stopped) };
                let text = serde_json::to_string(&message)?;
                if let Err(error) = sink.send(Message::text(text)).await {
                    *unsent = Some(message);
                    return Err(error.into());
                }
            }
            incoming = stream.next() => {
                let message = incoming.ok_or_else(|| BrokerError::Protocol("the broker closed the connection".into()))??;
                last_heard = Instant::now();
                match message {
                    Message::Text(text) => match serde_json::from_str::<FromBroker>(text.as_str()) {
                        Ok(message) => {
                            if events.send(LinkEvent::Message(message)).is_err() {
                                return Ok(Outcome::Stopped);
                            }
                        }
                        // A newer broker may send messages this version does not know.
                        Err(error) => tracing::warn!(%error, "unknown message from the broker"),
                    },
                    Message::Close(_) => return Err(BrokerError::Protocol("the broker closed the connection".into())),
                    _ => {}
                }
            }
            _ = ping.tick() => {
                if last_heard.elapsed() > SILENCE_LIMIT {
                    return Err(BrokerError::Timeout("the broker's answer to pings"));
                }
                sink.send(Message::Ping(Vec::new().into())).await?;
            }
        }
    }
}

async fn send(socket: &mut WebSocketStream<BrokerStream>, message: &ToBroker) -> Result<(), BrokerError> {
    socket.send(Message::text(serde_json::to_string(message)?)).await?;
    Ok(())
}

/// The next broker message during authentication, within the step timeout.
async fn next_message(socket: &mut WebSocketStream<BrokerStream>) -> Result<FromBroker, BrokerError> {
    let read = async {
        loop {
            let message = socket
                .next()
                .await
                .ok_or_else(|| BrokerError::Protocol("the broker closed the connection".into()))??;
            match message {
                Message::Text(text) => return Ok(serde_json::from_str(text.as_str())?),
                Message::Close(_) => return Err(BrokerError::Protocol("the broker closed the connection".into())),
                _ => {}
            }
        }
    };
    timeout(STEP_TIMEOUT, read).await.map_err(|_| BrokerError::Timeout("the broker's authentication"))?
}
