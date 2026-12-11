// SPDX-License-Identifier: MPL-2.0

//! The direct-mode signaling listener, design document 05.
//!
//! Clients connect with TLS on TCP 40400. The certificate carries the host's
//! device key, so a client that pinned the key checks it here. On the
//! WebSocket the client sends its hello with its device key and then its
//! first offer. The host loop takes the connection from there, and both
//! directions stay open for renegotiation until either side ends the session.

use std::fmt;
use std::net::{Ipv4Addr, Ipv6Addr, SocketAddr};
use std::sync::Arc;
use std::time::Duration;

use anyhow::{Context, anyhow, bail};
use arc_session::signaling::Signal;
use futures_util::{SinkExt, StreamExt};
use rustls::ServerConfig;
use rustls::server::{ClientHello, ResolvesServerCert};
use rustls::sign::CertifiedKey;
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::mpsc;
use tokio::time::timeout;
use tokio_rustls::TlsAcceptor;
use tokio_rustls::server::TlsStream;
use tokio_tungstenite::WebSocketStream;
use tokio_tungstenite::tungstenite::Message;

/// Time for the TLS handshake, the WebSocket upgrade, and each of the first two messages.
const HANDSHAKE_TIMEOUT: Duration = Duration::from_secs(10);

/// A client that sent its hello and its first offer.
pub struct IncomingConnection {
    pub peer: SocketAddr,
    /// Public device key as base64 SEC1, unverified.
    pub device_key: String,
    pub device_name: String,
    pub protocol_major: u32,
    pub offer_sdp: String,
    pub offer_signature: String,
    /// Later signals from the client, such as answers to renegotiation offers.
    pub signals_in: crossbeam_channel::Receiver<Signal>,
    /// Signals to the client. A bye closes the WebSocket after it is sent.
    pub signals_out: mpsc::UnboundedSender<Signal>,
}

/// Hands every TLS handshake the certificate of the device key.
struct DeviceCertificate(Arc<CertifiedKey>);

impl fmt::Debug for DeviceCertificate {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("DeviceCertificate")
    }
}

impl ResolvesServerCert for DeviceCertificate {
    fn resolve(&self, _client_hello: ClientHello<'_>) -> Option<Arc<CertifiedKey>> {
        Some(self.0.clone())
    }
}

/// Binds the listener on IPv4 and IPv6 and accepts connections on the
/// current tokio runtime. A host without IPv6 listens on IPv4 only.
pub async fn start(
    port: u16,
    certificate: Arc<CertifiedKey>,
    connections: crossbeam_channel::Sender<IncomingConnection>,
) -> anyhow::Result<()> {
    let config = ServerConfig::builder_with_provider(Arc::new(rustls::crypto::aws_lc_rs::default_provider()))
        .with_safe_default_protocol_versions()?
        .with_no_client_auth()
        .with_cert_resolver(Arc::new(DeviceCertificate(certificate)));
    let acceptor = TlsAcceptor::from(Arc::new(config));
    let ipv4 =
        TcpListener::bind((Ipv4Addr::UNSPECIFIED, port)).await.with_context(|| format!("TCP port {port} is taken"))?;
    tokio::spawn(accept_loop(ipv4, acceptor.clone(), connections.clone()));
    match TcpListener::bind((Ipv6Addr::UNSPECIFIED, port)).await {
        Ok(ipv6) => {
            tokio::spawn(accept_loop(ipv6, acceptor, connections));
        }
        Err(error) => tracing::warn!(%error, "no IPv6 signaling listener"),
    }
    tracing::info!(port, "signaling listener ready");
    Ok(())
}

async fn accept_loop(
    listener: TcpListener,
    acceptor: TlsAcceptor,
    connections: crossbeam_channel::Sender<IncomingConnection>,
) {
    loop {
        match listener.accept().await {
            Ok((stream, peer)) => {
                let acceptor = acceptor.clone();
                let connections = connections.clone();
                tokio::spawn(async move {
                    if let Err(error) = serve(stream, peer, acceptor, connections).await {
                        tracing::info!(%peer, "signaling connection ended: {error:#}");
                    }
                });
            }
            Err(error) => {
                tracing::warn!(%error, "accept failed");
                tokio::time::sleep(Duration::from_millis(100)).await;
            }
        }
    }
}

async fn serve(
    stream: TcpStream,
    peer: SocketAddr,
    acceptor: TlsAcceptor,
    connections: crossbeam_channel::Sender<IncomingConnection>,
) -> anyhow::Result<()> {
    stream.set_nodelay(true)?;
    let tls = timeout(HANDSHAKE_TIMEOUT, acceptor.accept(stream)).await.context("TLS handshake timed out")??;
    let mut socket = timeout(HANDSHAKE_TIMEOUT, tokio_tungstenite::accept_async(tls))
        .await
        .context("WebSocket upgrade timed out")??;
    let Signal::Hello { device_key, device_name, protocol_major } = next_signal(&mut socket).await? else {
        bail!("the first message is not a hello");
    };
    let Signal::Offer { sdp, signature } = next_signal(&mut socket).await? else {
        bail!("the second message is not an offer");
    };

    let (in_tx, in_rx) = crossbeam_channel::unbounded();
    let (out_tx, mut out_rx) = mpsc::unbounded_channel();
    let connection = IncomingConnection {
        peer,
        device_key,
        device_name,
        protocol_major,
        offer_sdp: sdp,
        offer_signature: signature,
        signals_in: in_rx,
        signals_out: out_tx,
    };
    connections.send(connection).map_err(|_| anyhow!("the host is shutting down"))?;

    let (mut sink, mut stream) = socket.split();
    let writer = async {
        while let Some(signal) = out_rx.recv().await {
            let bye = matches!(signal, Signal::Bye { .. });
            sink.send(Message::text(signal.to_json())).await?;
            if bye {
                sink.close().await?;
                break;
            }
        }
        anyhow::Ok(())
    };
    let reader = async {
        while let Some(message) = stream.next().await {
            match message? {
                Message::Text(text) => {
                    if in_tx.send(Signal::from_json(text.as_str())?).is_err() {
                        break;
                    }
                }
                Message::Close(_) => break,
                _ => {}
            }
        }
        anyhow::Ok(())
    };
    // The session ends when either direction ends. Dropping the sender
    // of incoming signals tells the host loop.
    tokio::select! {
        result = writer => result,
        result = reader => result,
    }
}

/// Reads the next signal within the handshake timeout.
async fn next_signal(socket: &mut WebSocketStream<TlsStream<TcpStream>>) -> anyhow::Result<Signal> {
    let read = async {
        loop {
            match socket.next().await.ok_or_else(|| anyhow!("the client closed the connection"))?? {
                Message::Text(text) => return Ok(Signal::from_json(text.as_str())?),
                Message::Close(_) => bail!("the client closed the connection"),
                _ => {}
            }
        }
    };
    timeout(HANDSHAKE_TIMEOUT, read).await.context("the client sent nothing in time")?
}
