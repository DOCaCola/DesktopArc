// SPDX-License-Identifier: MPL-2.0

//! Local network advertising of `_desktoparc._tcp`, design document 15.
//!
//! Windows hosts answer queries through mdns-sd. The advertiser is limited to
//! the interface addresses that arc-host takes from networks in the Private
//! and Domain profiles, and it sends goodbye packets when it stops.

mod record;

use std::net::IpAddr;

use mdns_sd::{DaemonEvent, IfKind, Receiver, ServiceDaemon, ServiceInfo};

pub use record::{HostOs, ServiceRecord};

#[derive(Debug, thiserror::Error)]
pub enum DiscoveryError {
    #[error("mDNS failed: {0}")]
    Mdns(#[from] mdns_sd::Error),
}

/// Advertises one host instance while the direct-mode listener runs.
pub struct MdnsAdvertiser {
    daemon: ServiceDaemon,
    record: ServiceRecord,
    addresses: Vec<IpAddr>,
    registered: Option<String>,
}

impl MdnsAdvertiser {
    /// Starts the responder without any interface. The host calls
    /// [`MdnsAdvertiser::set_addresses`] once it knows which networks allow advertising.
    pub fn new(record: ServiceRecord) -> Result<MdnsAdvertiser, DiscoveryError> {
        let daemon = ServiceDaemon::new()?;
        daemon.disable_interface(IfKind::All)?;
        Ok(MdnsAdvertiser { daemon, record, addresses: Vec::new(), registered: None })
    }

    /// Events of the responder, among them the new instance name after a name conflict.
    pub fn events(&self) -> Result<Receiver<DaemonEvent>, DiscoveryError> {
        Ok(self.daemon.monitor()?)
    }

    /// Advertises on exactly these addresses. An empty list ends advertising
    /// with goodbye packets.
    pub fn set_addresses(&mut self, mut addresses: Vec<IpAddr>) -> Result<(), DiscoveryError> {
        addresses.sort();
        addresses.dedup();
        if addresses == self.addresses {
            return Ok(());
        }
        self.unregister()?;
        for address in &self.addresses {
            self.daemon.disable_interface(IfKind::Addr(*address))?;
        }
        for address in &addresses {
            self.daemon.enable_interface(IfKind::Addr(*address))?;
        }
        self.addresses = addresses;
        if self.addresses.is_empty() {
            tracing::info!("local network advertising paused, no Private or Domain network");
            return Ok(());
        }
        let info = ServiceInfo::new(
            arc_proto::SERVICE_TYPE,
            &self.record.instance,
            &self.record.mdns_host_name(),
            self.addresses.as_slice(),
            self.record.port,
            self.record.txt().as_slice(),
        )?;
        let fullname = info.get_fullname().to_string();
        self.daemon.register(info)?;
        tracing::info!(instance = %self.record.instance, addresses = ?self.addresses, "advertising on the local network");
        self.registered = Some(fullname);
        Ok(())
    }

    /// Sends goodbye packets and shuts the responder down.
    pub fn stop(mut self) -> Result<(), DiscoveryError> {
        self.unregister()?;
        self.daemon.shutdown()?;
        Ok(())
    }

    fn unregister(&mut self) -> Result<(), DiscoveryError> {
        if let Some(fullname) = self.registered.take() {
            // The receiver reports when the goodbye packets went out. Waiting
            // for it keeps a quick re-registration from racing the goodbye.
            let status = self.daemon.unregister(&fullname)?;
            let _ = status.recv_timeout(std::time::Duration::from_secs(2));
        }
        Ok(())
    }
}
