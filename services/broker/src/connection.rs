// SPDX-License-Identifier: MPL-2.0

//! A device's WebSocket: the challenge, authentication, and the messages in
//! both directions.

use std::sync::Arc;
use std::time::{Duration, Instant};

use anyhow::{Context, bail};
use arc_broker_proto::{FromBroker, ToBroker};
use axum::extract::ws::{CloseFrame, Message, WebSocket, close_code};
use data_encoding::BASE64;
use futures_util::stream::{SplitSink, SplitStream};
use futures_util::{SinkExt, StreamExt};
use tokio::sync::mpsc::{self, UnboundedReceiver};

use crate::hub::{Hub, Outgoing};
use crate::store::DeviceRecord;

/// The broker closes connections that do not authenticate within this time.
const AUTHENTICATION_TIME: Duration = Duration::from_secs(10);
const PING_INTERVAL: Duration = Duration::from_secs(25);
/// A device that sends nothing, not even a pong, for this long is gone.
const SILENCE_LIMIT: Duration = Duration::from_secs(60);

fn text(message: &FromBroker) -> Message {
    Message::Text(serde_json::to_string(message).expect("broker messages serialize").into())
}

fn close(code: u16, reason: &str) -> Message {
    Message::Close(Some(CloseFrame { code, reason: reason.into() }))
}

pub async fn run(hub: Arc<Hub>, origin: String, socket: WebSocket) {
    if let Err(error) = serve(&hub, &origin, socket).await {
        tracing::info!("a broker connection ended: {error:#}");
    }
}

async fn serve(hub: &Hub, origin: &str, socket: WebSocket) -> anyhow::Result<()> {
    let (mut sink, mut stream) = socket.split();
    let nonce: [u8; 32] = rand::random();
    sink.send(text(&FromBroker::Challenge { nonce: BASE64.encode(&nonce) })).await?;

    let first = tokio::time::timeout(AUTHENTICATION_TIME, stream.next())
        .await
        .context("the device did not authenticate in time")?
        .context("the device closed the connection before authenticating")??;
    let Message::Text(first) = first else { bail!("the device sent {first:?} before authenticating") };
    let ToBroker::Authenticate { key, name, platform, protocol_major, signature } = serde_json::from_str(&first)?
    else {
        bail!("the device sent another message before authenticating");
    };
    let verifying_key = arc_identity::decode_public_key(&BASE64.decode(key.as_bytes())?)?;
    arc_identity::verify_broker_challenge(&verifying_key, origin, &nonce, &BASE64.decode(signature.as_bytes())?)?;
    let key = BASE64.encode(&arc_identity::encode_public_key(&verifying_key));

    let Some(record) = hub.store().device_by_key(&key)? else {
        sink.send(text(&FromBroker::UnknownDevice)).await?;
        sink.send(close(close_code::NORMAL, "unknown device")).await?;
        return Ok(());
    };
    hub.store().update_device(&record.device_id, &name, &platform)?;
    let account = hub.store().account(record.account_id)?.to_proto();
    let device_id = record.device_id.clone();
    let (outgoing, mut outgoing_rx) = mpsc::unbounded_channel();
    let connection_id = hub.attach(DeviceRecord { name, platform, ..record }, account, protocol_major, outgoing)?;
    let result = pump(hub, &device_id, connection_id, &mut sink, &mut stream, &mut outgoing_rx).await;
    hub.detach(&device_id, connection_id)?;
    result
}

/// Moves messages in both directions until the device or the hub ends the connection.
async fn pump(
    hub: &Hub,
    device_id: &str,
    connection_id: u64,
    sink: &mut SplitSink<WebSocket, Message>,
    stream: &mut SplitStream<WebSocket>,
    outgoing: &mut UnboundedReceiver<Outgoing>,
) -> anyhow::Result<()> {
    let mut ping = tokio::time::interval(PING_INTERVAL);
    let mut last_heard = Instant::now();
    loop {
        tokio::select! {
            frame = stream.next() => match frame {
                None | Some(Ok(Message::Close(_))) => return Ok(()),
                Some(Err(error)) => return Err(error.into()),
                Some(Ok(Message::Text(message))) => {
                    last_heard = Instant::now();
                    let message = serde_json::from_str(&message).context("the device sent a message that does not parse")?;
                    hub.handle(device_id, connection_id, message)?;
                }
                Some(Ok(_)) => last_heard = Instant::now(),
            },
            message = outgoing.recv() => match message {
                Some(Outgoing::Message(message)) => sink.send(text(&message)).await?,
                Some(Outgoing::Close(reason)) => {
                    sink.send(close(close_code::NORMAL, reason)).await?;
                    return Ok(());
                }
                None => return Ok(()),
            },
            _ = ping.tick() => {
                if last_heard.elapsed() > SILENCE_LIMIT {
                    bail!("the device stopped answering");
                }
                sink.send(Message::Ping(Default::default())).await?;
            }
        }
    }
}
