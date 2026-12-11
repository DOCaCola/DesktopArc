// SPDX-License-Identifier: MPL-2.0

use std::net::SocketAddr;
use std::path::{Path, PathBuf};

use anyhow::Context;
use serde::Deserialize;

/// The broker's TOML configuration, design document 19.
#[derive(Clone, Debug, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Config {
    /// Address and port, such as `0.0.0.0:443`.
    pub listen: SocketAddr,
    /// The address devices use, such as `https://broker.example.com`, which
    /// is also the origin that devices sign.
    pub public_url: String,
    /// Certificate and key files. Without them the broker serves plain HTTP
    /// behind a TLS front end.
    pub tls: Option<TlsFiles>,
    /// Path of the SQLite file.
    pub database: PathBuf,
    #[serde(default)]
    pub registration: Registration,
    pub relays: Option<RelayConfig>,
}

#[derive(Clone, Debug, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct TlsFiles {
    pub certificate: PathBuf,
    pub key: PathBuf,
}

/// Whether the sign-in page lets people create accounts.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum Registration {
    #[default]
    Closed,
    Open,
}

/// STUN and TURN addresses and the secret that the broker shares with coturn.
#[derive(Clone, Debug, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct RelayConfig {
    pub urls: Vec<String>,
    pub secret: String,
}

impl Config {
    pub fn load(path: &Path) -> anyhow::Result<Config> {
        let text = std::fs::read_to_string(path).with_context(|| format!("reading {}", path.display()))?;
        toml::from_str(&text).with_context(|| format!("parsing {}", path.display()))
    }

    /// The public URL without a trailing slash, which devices sign as the origin.
    pub fn origin(&self) -> &str {
        self.public_url.trim_end_matches('/')
    }
}
