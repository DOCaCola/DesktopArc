// SPDX-License-Identifier: MPL-2.0

use std::net::IpAddr;

use mdns_sd::{DaemonEvent, IfKind, Receiver, ServiceDaemon, ServiceInfo};

use crate::{DiscoveryError, ServiceRecord};

/// Advertises one host instance while the direct-mode listener runs.
pub struct MdnsAdvertiser {
    daemon: ServiceDaemon,
    events: Receiver<DaemonEvent>,
    record: ServiceRecord,
    addresses: Vec<IpAddr>,
    registered: Option<String>,
}

impl MdnsAdvertiser {
    /// Starts the responder without any interface. The host calls
    /// [`MdnsAdvertiser::set_network`] once it knows which networks allow advertising.
    pub fn new(record: ServiceRecord) -> Result<MdnsAdvertiser, DiscoveryError> {
        let daemon = ServiceDaemon::new()?;
        daemon.disable_interface(IfKind::All)?;
        let events = daemon.monitor()?;
        Ok(MdnsAdvertiser { daemon, events, record, addresses: Vec::new(), registered: None })
    }

    /// Logs the names the responder changed since the last call, after
    /// another device on the network claimed them.
    pub fn log_name_changes(&self) {
        for event in self.events.try_iter() {
            if let DaemonEvent::NameChange(change) = event {
                tracing::warn!(
                    original = %change.original,
                    new_name = %change.new_name,
                    record = ?change.rr_type,
                    "mDNS name conflict, advertising under a new name"
                );
            }
        }
    }

    /// Advertises on exactly these addresses, with these adapter addresses
    /// in the TXT key `mac`. An empty address list ends advertising with
    /// goodbye packets.
    pub fn set_network(
        &mut self,
        mut addresses: Vec<IpAddr>,
        mac_addresses: Vec<String>,
    ) -> Result<(), DiscoveryError> {
        addresses.sort();
        addresses.dedup();
        if addresses == self.addresses && mac_addresses == self.record.mac_addresses {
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
        self.record.mac_addresses = mac_addresses;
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
