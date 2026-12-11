// SPDX-License-Identifier: MPL-2.0

//! Local network discovery of `_desktoparc._tcp`, design document 15.
//!
//! Windows hosts answer queries through mdns-sd, behind the feature
//! `advertiser`. The advertiser is limited to the interface addresses that
//! arc-host takes from networks in the Private and Domain profiles, and it
//! sends goodbye packets when it stops. Clients find hosts with one-shot
//! queries through [`OneShotBrowser`].

#[cfg(feature = "advertiser")]
mod advertiser;
mod browser;
mod record;

#[cfg(feature = "advertiser")]
pub use advertiser::MdnsAdvertiser;
pub use browser::{NearbyEvent, NearbyHost, OneShotBrowser};
pub use record::{HostOs, ServiceRecord};

#[derive(Debug, thiserror::Error)]
pub enum DiscoveryError {
    #[cfg(feature = "advertiser")]
    #[error("mDNS failed: {0}")]
    Mdns(#[from] mdns_sd::Error),
    #[error("network error: {0}")]
    Io(#[from] std::io::Error),
    #[error("DNS packet error: {0}")]
    Packet(#[from] simple_dns::SimpleDnsError),
}
