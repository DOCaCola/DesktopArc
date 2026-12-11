// SPDX-License-Identifier: MPL-2.0

//! Hosts on the local network for the computer list, design document 15.

use std::sync::{Arc, Mutex};
use std::time::Duration;

use arc_discovery::{HostOs, NearbyEvent, NearbyHost, OneShotBrowser};
use tokio::sync::oneshot;

use crate::{ClientError, HostPlatform};

/// Time between query rounds.
const QUERY_INTERVAL: Duration = Duration::from_secs(5);

/// Wakes a sleeping host with a magic packet for each of its adapter
/// addresses, sent as a broadcast on every local network. It works when
/// the Mac shares a network segment with the host.
#[uniffi::export]
pub fn wake_host(mac_addresses: Vec<String>) -> Result<(), ClientError> {
    arc_discovery::wake(&mac_addresses).map_err(|error| ClientError::Wake { message: error.to_string() })
}

/// A host that answered on the local network.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct NearbyHostInfo {
    /// The host's display name, unique on the network.
    pub name: String,
    /// Short ID of the host key, which matches the host to a saved computer.
    pub id: Option<String>,
    pub platform: Option<HostPlatform>,
    /// The host's protocol major version. A version above the client's own
    /// marks a host that needs a newer client.
    pub protocol_version: Option<u32>,
    /// `.local` host name, which the system resolver also finds.
    pub host_name: String,
    /// Signaling port for `ClientConfig::port`.
    pub port: u16,
    /// IP addresses for `ClientConfig::host`, those on the client's own subnets first.
    pub addresses: Vec<String>,
    /// The host's adapter addresses for Wake-on-LAN, as six colon-separated hex bytes.
    pub mac_addresses: Vec<String>,
}

/// Receives the hosts on the local network. The calls come from the
/// browser's own thread.
#[uniffi::export(with_foreign)]
pub trait NearbyDelegate: Send + Sync {
    fn on_host_found(&self, host: NearbyHostInfo);
    /// A known host changed its name, addresses, port, or keys.
    fn on_host_updated(&self, host: NearbyHostInfo);
    /// The host missed three query rounds in a row. Carries its last record.
    fn on_host_lost(&self, host: NearbyHostInfo);
}

/// Queries the local network every 5 seconds while it exists. The client
/// keeps it while the computer list is visible. Calling
/// [`NearbyBrowser::stop`] or releasing it ends the queries.
#[derive(uniffi::Object)]
pub struct NearbyBrowser {
    stop: Mutex<Option<oneshot::Sender<()>>>,
}

#[uniffi::export]
impl NearbyBrowser {
    #[uniffi::constructor]
    pub fn start(delegate: Arc<dyn NearbyDelegate>) -> Arc<NearbyBrowser> {
        let (stop, stopped) = oneshot::channel();
        std::thread::Builder::new()
            .name("arc-nearby".to_string())
            .spawn(move || {
                let runtime = tokio::runtime::Builder::new_current_thread()
                    .enable_all()
                    .build()
                    .expect("the nearby browser runtime starts");
                runtime.block_on(browse(delegate, stopped));
            })
            .expect("the nearby browser thread starts");
        Arc::new(NearbyBrowser { stop: Mutex::new(Some(stop)) })
    }

    /// Ends the queries. The delegate gets no further calls after the current one.
    pub fn stop(&self) {
        self.stop.lock().expect("the stop sender is intact").take();
    }
}

async fn browse(delegate: Arc<dyn NearbyDelegate>, mut stopped: oneshot::Receiver<()>) {
    let mut browser = OneShotBrowser::new();
    let mut rounds = tokio::time::interval(QUERY_INTERVAL);
    loop {
        let result = tokio::select! {
            _ = &mut stopped => return,
            result = async {
                rounds.tick().await;
                browser.query().await
            } => result,
        };
        match result {
            Ok(events) => events.into_iter().for_each(|event| report(delegate.as_ref(), event)),
            Err(error) => tracing::warn!(%error, "local network query failed"),
        }
    }
}

fn report(delegate: &dyn NearbyDelegate, event: NearbyEvent) {
    match event {
        NearbyEvent::Found(host) => delegate.on_host_found(host_info(host)),
        NearbyEvent::Updated(host) => delegate.on_host_updated(host_info(host)),
        NearbyEvent::Lost(host) => delegate.on_host_lost(host_info(host)),
    }
}

fn host_info(host: NearbyHost) -> NearbyHostInfo {
    NearbyHostInfo {
        name: host.instance,
        id: host.key_id,
        platform: host.os.map(|os| match os {
            HostOs::Windows => HostPlatform::Windows,
            HostOs::Mac => HostPlatform::Mac,
        }),
        protocol_version: host.protocol_version,
        host_name: host.host_name,
        port: host.port,
        addresses: host.addresses.iter().map(ToString::to_string).collect(),
        mac_addresses: host.mac_addresses,
    }
}
