// SPDX-License-Identifier: MPL-2.0

//! The DesktopArc broker, design document 19. It enrolls devices into
//! accounts, keeps a WebSocket to every enrolled device for presence and
//! incoming sessions, forwards signaling between clients and hosts, and hands
//! out relay credentials. Session content never passes through it.

pub mod config;
mod connection;
mod enrollment;
pub mod hub;
mod relays;
pub mod store;
mod web;

use std::net::SocketAddr;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant, SystemTime};

use anyhow::Context;
use arc_broker_proto::CONNECT_PATH;
use arc_broker_proto::enroll::{AUTHORIZE_PATH, ENROLL_PATH, TOKEN_PATH};
use axum::Router;
use axum::extract::{State, WebSocketUpgrade};
use axum::response::Response;
use axum::routing::{get, post};
use rustls::pki_types::pem::PemObject;
use rustls::pki_types::{CertificateDer, PrivateKeyDer};
use sha2::{Digest, Sha256};

use crate::config::{Config, TlsFiles};
use crate::hub::Hub;
use crate::store::Store;

const SWEEP_INTERVAL: Duration = Duration::from_secs(5);

pub fn unix_now() -> u64 {
    SystemTime::now().duration_since(SystemTime::UNIX_EPOCH).expect("the clock is after 1970").as_secs()
}

/// The broker's shared state.
pub struct App {
    pub config: Config,
    pub hub: Arc<Hub>,
    logins: Mutex<web::LoginLimiter>,
}

impl App {
    pub fn open(config: Config) -> anyhow::Result<Arc<App>> {
        let store = Store::open(&config.database).with_context(|| format!("opening {}", config.database.display()))?;
        let hub = Arc::new(Hub::new(Arc::new(store), config.relays.clone()));
        Ok(Arc::new(App { config, hub, logins: Mutex::default() }))
    }

    /// Ends abandoned sessions, applies device removals from the command
    /// line, and forgets expired codes, tokens, web sign-ins, and rate
    /// limits, until the runtime stops.
    pub fn spawn_sweeper(self: &Arc<App>) {
        let app = self.clone();
        tokio::spawn(async move {
            let mut interval = tokio::time::interval(SWEEP_INTERVAL);
            loop {
                interval.tick().await;
                app.hub.sweep();
                if let Err(error) = app.hub.apply_removals() {
                    tracing::error!("applying device removals failed: {error}");
                }
                app.logins.lock().expect("the login limiter panicked").purge(Instant::now());
                if let Err(error) = app.hub.store().purge(unix_now()) {
                    tracing::error!("purging expired records failed: {error}");
                }
            }
        });
    }
}

pub fn router(app: Arc<App>) -> Router {
    Router::new()
        .route(CONNECT_PATH, get(connect))
        .route(AUTHORIZE_PATH, post(enrollment::authorize))
        .route(TOKEN_PATH, post(enrollment::token))
        .route(ENROLL_PATH, post(enrollment::enroll))
        .merge(web::routes(&app))
        .with_state(app)
}

async fn connect(State(app): State<Arc<App>>, upgrade: WebSocketUpgrade) -> Response {
    upgrade.on_upgrade(move |socket| connection::run(app.hub.clone(), app.config.origin().to_string(), socket))
}

/// SHA-256 of a certificate in lowercase hex, the pin in a broker address
/// such as `https://broker.example.com/#sha256=…`.
pub fn certificate_fingerprint(certificate: &[u8]) -> String {
    data_encoding::HEXLOWER.encode(&Sha256::digest(certificate))
}

fn tls_config(files: &TlsFiles) -> anyhow::Result<(rustls::ServerConfig, String)> {
    let chain: Vec<CertificateDer> = CertificateDer::pem_file_iter(&files.certificate)
        .with_context(|| format!("reading {}", files.certificate.display()))?
        .collect::<Result<_, _>>()?;
    let key = PrivateKeyDer::from_pem_file(&files.key).with_context(|| format!("reading {}", files.key.display()))?;
    let fingerprint = certificate_fingerprint(chain.first().context("the certificate file holds no certificate")?);
    let provider = Arc::new(rustls::crypto::aws_lc_rs::default_provider());
    let mut config = rustls::ServerConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()?
        .with_no_client_auth()
        .with_single_cert(chain, key)?;
    config.alpn_protocols = vec![b"http/1.1".to_vec()];
    Ok((config, fingerprint))
}

/// Runs the broker until the process ends.
pub async fn serve(config: Config) -> anyhow::Result<()> {
    let tls = config.tls.as_ref().map(tls_config).transpose()?;
    let listen = config.listen;
    let origin = config.origin().to_string();
    let app = App::open(config)?;
    app.spawn_sweeper();
    let service = router(app).into_make_service_with_connect_info::<SocketAddr>();
    match tls {
        Some((tls, fingerprint)) => {
            tracing::info!("certificate SHA-256 {fingerprint}, pinned broker address {origin}/#sha256={fingerprint}");
            let tls = axum_server::tls_rustls::RustlsConfig::from_config(Arc::new(tls));
            tracing::info!("listening on {listen} with TLS");
            axum_server::bind_rustls(listen, tls).serve(service).await?;
        }
        None => {
            let listener = tokio::net::TcpListener::bind(listen).await?;
            tracing::info!("listening on {listen} without TLS");
            axum::serve(listener, service).await?;
        }
    }
    Ok(())
}
