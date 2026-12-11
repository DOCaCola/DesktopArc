// SPDX-License-Identifier: MPL-2.0

//! The TLS WebSocket to the host's signaling listener, design document 05,
//! and the signals of brokered sessions, design document 19.
//!
//! The host's certificate is self-signed with its device key. The client
//! takes the key from the certificate, compares its fingerprint with the pin
//! when one exists, and checks the host's signatures over its session
//! descriptions with the same key. Brokered sessions take the host's key
//! from the account's host list instead.

use std::sync::{Arc, OnceLock};
use std::time::Duration;

use anyhow::Context;

use crate::SessionEnd;
use crate::worker::{ConnectionLost, SessionEnded};
use arc_identity::{Fingerprint, VerifyingKey};
use arc_session::signaling::Signal;
use futures_util::{SinkExt, StreamExt};
use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::crypto::{WebPkiSupportedAlgorithms, verify_tls12_signature, verify_tls13_signature};
use rustls::pki_types::{CertificateDer, ServerName, UnixTime};
use rustls::{CertificateError, DigitallySignedStruct, OtherError, SignatureScheme};
use tokio::net::TcpStream;
use tokio::sync::mpsc;
use tokio::task::JoinHandle;
use tokio::time::timeout;
use tokio_rustls::TlsConnector;
use tokio_rustls::client::TlsStream;
use tokio_tungstenite::WebSocketStream;
use tokio_tungstenite::tungstenite::Message;
use x509_cert::der::Decode;

/// Time for the TCP connection, the TLS handshake, and the WebSocket upgrade each.
const CONNECT_TIMEOUT: Duration = Duration::from_secs(10);

/// An open signaling connection.
pub(crate) struct Signaling {
    /// The device key from the host's certificate or the account's host list.
    pub host_key: VerifyingKey,
    pub incoming: crossbeam_channel::Receiver<Signal>,
    outgoing: mpsc::UnboundedSender<Signal>,
    /// The task that moves signals, which ends after a bye went out or the host closed the connection.
    pub task: JoinHandle<()>,
    /// Brokered sessions trickle their candidates as `candidate` signals.
    pub trickle: bool,
}

impl Signaling {
    pub fn new(
        host_key: VerifyingKey,
        incoming: crossbeam_channel::Receiver<Signal>,
        outgoing: mpsc::UnboundedSender<Signal>,
        task: JoinHandle<()>,
        trickle: bool,
    ) -> Signaling {
        Signaling { host_key, incoming, outgoing, task, trickle }
    }

    pub fn send(&self, signal: Signal) -> anyhow::Result<()> {
        self.outgoing.send(signal).map_err(|_| ConnectionLost("the signaling connection closed".into()).into())
    }
}

#[derive(Debug, thiserror::Error)]
#[error("the host's key does not match the key pinned for this host")]
struct HostKeyMismatch;

/// Ends a session whose host presented another key than the pinned one.
pub(crate) fn host_key_changed(pinned: Fingerprint, presented: Fingerprint) -> SessionEnded {
    let end = SessionEnd::HostKeyChanged {
        pinned_fingerprint: pinned.to_hex(),
        pinned_fingerprint_display: pinned.display_groups(),
        presented_fingerprint: presented.to_hex(),
        presented_fingerprint_display: presented.display_groups(),
    };
    SessionEnded { end, message: HostKeyMismatch.to_string() }
}

/// Accepts the host's self-signed certificate when its key matches the pin,
/// or any key on first use, and keeps the fingerprint of the key the host
/// presented.
#[derive(Debug)]
struct HostKeyVerifier {
    pinned: Option<Fingerprint>,
    presented: Arc<OnceLock<Fingerprint>>,
    algorithms: WebPkiSupportedAlgorithms,
}

impl ServerCertVerifier for HostKeyVerifier {
    fn verify_server_cert(
        &self,
        end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _server_name: &ServerName<'_>,
        _ocsp_response: &[u8],
        _now: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        let key = certificate_key(end_entity).map_err(|error| {
            let error: Box<dyn std::error::Error + Send + Sync> = error.into();
            rustls::Error::InvalidCertificate(CertificateError::Other(OtherError(Arc::from(error))))
        })?;
        let presented = *self.presented.get_or_init(|| Fingerprint::of(&key));
        match self.pinned {
            Some(pinned) if presented != pinned => {
                Err(rustls::Error::InvalidCertificate(CertificateError::Other(OtherError(Arc::new(HostKeyMismatch)))))
            }
            _ => Ok(ServerCertVerified::assertion()),
        }
    }

    fn verify_tls12_signature(
        &self,
        message: &[u8],
        certificate: &CertificateDer<'_>,
        signature: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        verify_tls12_signature(message, certificate, signature, &self.algorithms)
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        certificate: &CertificateDer<'_>,
        signature: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        verify_tls13_signature(message, certificate, signature, &self.algorithms)
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.algorithms.supported_schemes()
    }
}

/// The P-256 device key that a host certificate carries as its public key.
fn certificate_key(der: &[u8]) -> anyhow::Result<VerifyingKey> {
    let certificate = x509_cert::Certificate::from_der(der).context("the host certificate does not parse")?;
    let point = certificate
        .tbs_certificate
        .subject_public_key_info
        .subject_public_key
        .as_bytes()
        .context("the host certificate's key has unused bits")?;
    Ok(arc_identity::decode_public_key(point)?)
}

/// Opens the TLS WebSocket and starts the task that moves signals on the current runtime.
pub(crate) async fn connect(host: &str, port: u16, pinned: Option<Fingerprint>) -> anyhow::Result<Signaling> {
    let unreachable = |message: String| SessionEnded { end: SessionEnd::HostUnreachable, message };
    let tcp = timeout(CONNECT_TIMEOUT, TcpStream::connect((host, port)))
        .await
        .map_err(|_| unreachable(format!("{host} did not answer on port {port}")))?
        .map_err(|error| unreachable(format!("no connection to {host} on port {port}: {error}")))?;
    tcp.set_nodelay(true)?;

    let provider = Arc::new(rustls::crypto::aws_lc_rs::default_provider());
    let presented = Arc::new(OnceLock::new());
    let verifier = HostKeyVerifier {
        pinned,
        presented: presented.clone(),
        algorithms: provider.signature_verification_algorithms,
    };
    let config = rustls::ClientConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()?
        .dangerous()
        .with_custom_certificate_verifier(Arc::new(verifier))
        .with_no_client_auth();
    let server_name =
        ServerName::try_from(host.to_string()).with_context(|| format!("{host} is no valid host name"))?;
    let handshake = timeout(CONNECT_TIMEOUT, TlsConnector::from(Arc::new(config)).connect(server_name, tcp))
        .await
        .context("the TLS handshake timed out")?;
    let tls = match (handshake, pinned, presented.get()) {
        (Ok(tls), _, _) => tls,
        (Err(_), Some(pinned), Some(&presented)) if presented != pinned => {
            return Err(host_key_changed(pinned, presented).into());
        }
        (Err(error), _, _) => return Err(anyhow::Error::new(error).context("the TLS handshake failed")),
    };
    let certificate =
        tls.get_ref().1.peer_certificates().and_then(|chain| chain.first()).context("the host sent no certificate")?;
    let host_key = certificate_key(certificate)?;

    let authority = if host.contains(':') { format!("[{host}]:{port}") } else { format!("{host}:{port}") };
    let (socket, _response) =
        timeout(CONNECT_TIMEOUT, tokio_tungstenite::client_async(format!("wss://{authority}/"), tls))
            .await
            .context("the WebSocket upgrade timed out")?
            .context("the WebSocket upgrade failed")?;

    let (incoming_tx, incoming) = crossbeam_channel::unbounded();
    let (outgoing, outgoing_rx) = mpsc::unbounded_channel();
    let task = tokio::spawn(pump(socket, incoming_tx, outgoing_rx));
    Ok(Signaling::new(host_key, incoming, outgoing, task, false))
}

/// Moves signals in both directions until either ends. Dropping the sender
/// of incoming signals tells the session that the connection closed.
async fn pump(
    socket: WebSocketStream<TlsStream<TcpStream>>,
    incoming: crossbeam_channel::Sender<Signal>,
    mut outgoing: mpsc::UnboundedReceiver<Signal>,
) {
    let (mut sink, mut stream) = socket.split();
    let writer = async {
        while let Some(signal) = outgoing.recv().await {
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
                    if incoming.send(Signal::from_json(text.as_str())?).is_err() {
                        break;
                    }
                }
                Message::Close(_) => break,
                _ => {}
            }
        }
        anyhow::Ok(())
    };
    let result = tokio::select! {
        result = writer => result,
        result = reader => result,
    };
    if let Err(error) = result {
        tracing::info!("signaling connection ended: {error:#}");
    }
}
