// SPDX-License-Identifier: MPL-2.0

//! TLS connections to the broker, directly or through an HTTP CONNECT tunnel.

use std::sync::Arc;

use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::crypto::{WebPkiSupportedAlgorithms, verify_tls12_signature, verify_tls13_signature};
use rustls::pki_types::{CertificateDer, ServerName, UnixTime};
use rustls::{CertificateError, ClientConfig, DigitallySignedStruct, SignatureScheme};
use sha2::{Digest, Sha256};
use tokio::net::TcpStream;
use tokio_rustls::TlsConnector;
use tokio_rustls::client::TlsStream;

use arc_transport::proxy::HttpProxy;

use crate::{BrokerAddress, BrokerError};

pub(crate) type BrokerStream = TlsStream<TcpStream>;

/// Opens a TLS connection to the broker. The TCP connection, through the
/// proxy when one is set, comes from arc-transport, which opens TURN
/// connections the same way.
pub(crate) async fn open(address: &BrokerAddress, proxy: Option<&str>) -> Result<BrokerStream, BrokerError> {
    let proxy = proxy.map(HttpProxy::parse).transpose()?;
    let (host, port) = (address.host().to_string(), address.port());
    let tcp = tokio::task::spawn_blocking(move || arc_transport::proxy::connect(&host, port, proxy.as_ref()))
        .await
        .map_err(std::io::Error::other)??;
    tcp.set_nonblocking(true)?;
    let tcp = TcpStream::from_std(tcp)?;
    let name = ServerName::try_from(address.host().to_string())
        .map_err(|_| BrokerError::InvalidAddress(address.origin().to_string()))?;
    let connector = TlsConnector::from(tls_config(address.pin())?);
    Ok(connector.connect(name, tcp).await?)
}

fn tls_config(pin: Option<[u8; 32]>) -> Result<Arc<ClientConfig>, BrokerError> {
    let provider = Arc::new(rustls::crypto::aws_lc_rs::default_provider());
    let verifier: Arc<dyn ServerCertVerifier> = match pin {
        Some(pin) => Arc::new(PinnedCertificate { pin, algorithms: provider.signature_verification_algorithms }),
        None => Arc::new(rustls_platform_verifier::Verifier::new(provider.clone())?),
    };
    let config = ClientConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()?
        .dangerous()
        .with_custom_certificate_verifier(verifier)
        .with_no_client_auth();
    Ok(Arc::new(config))
}

/// Accepts exactly the certificate whose SHA-256 the broker address carries,
/// for a self-hosted broker with a self-signed certificate.
#[derive(Debug)]
struct PinnedCertificate {
    pin: [u8; 32],
    algorithms: WebPkiSupportedAlgorithms,
}

impl ServerCertVerifier for PinnedCertificate {
    fn verify_server_cert(
        &self,
        end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _server_name: &ServerName<'_>,
        _ocsp_response: &[u8],
        _now: UnixTime,
    ) -> Result<ServerCertVerified, rustls::Error> {
        if Sha256::digest(end_entity.as_ref())[..] == self.pin[..] {
            Ok(ServerCertVerified::assertion())
        } else {
            Err(rustls::Error::InvalidCertificate(CertificateError::ApplicationVerificationFailure))
        }
    }

    fn verify_tls12_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        verify_tls12_signature(message, cert, dss, &self.algorithms)
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, rustls::Error> {
        verify_tls13_signature(message, cert, dss, &self.algorithms)
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.algorithms.supported_schemes()
    }
}
