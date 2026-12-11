// SPDX-License-Identifier: MPL-2.0

use std::net::{IpAddr, SocketAddr};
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
    /// Addresses of reverse proxies in front of the broker. For requests
    /// from them, the sign-in rate limit counts the address that the proxy
    /// appended to `X-Forwarded-For`.
    #[serde(default)]
    pub trusted_proxies: Vec<IpAddr>,
    /// Path of the SQLite file.
    pub database: PathBuf,
    #[serde(default)]
    pub registration: Registration,
    pub relays: Option<RelayConfig>,
    /// The origin of `public_url`, computed at load.
    #[serde(skip)]
    origin: String,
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
        Config::parse(&text).with_context(|| format!("parsing {}", path.display()))
    }

    pub fn parse(text: &str) -> anyhow::Result<Config> {
        let mut config: Config = toml::from_str(text)?;
        let url = url::Url::parse(&config.public_url).with_context(|| format!("public_url {}", config.public_url))?;
        config.origin = url.origin().ascii_serialization();
        Ok(config)
    }

    /// Scheme, host, and a port other than the scheme's default, as in
    /// `https://broker.example.com`, which devices sign.
    pub fn origin(&self) -> &str {
        &self.origin
    }
}
