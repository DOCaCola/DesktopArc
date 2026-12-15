// SPDX-License-Identifier: MPL-2.0

//! Startup and shutdown of the host's parts.

use std::sync::Arc;
use std::time::Duration;

use anyhow::Context;
use arc_discovery::{HostOs, ServiceRecord};
use arc_identity::DeviceKey;
use crossbeam_channel::Receiver;
use windows::Win32::System::SystemInformation::{ComputerNameDnsHostname, GetComputerNameExW};
use windows::core::PWSTR;

use crate::admin::AdminContext;
use crate::agent::{AgentSettings, Supervisor};
use crate::broker::BrokerHost;
use crate::config::HostConfig;
use crate::console::ConsoleSignIn;
use crate::discovery::Discovery;
use crate::host_loop::{Channels, HostLoop};
use crate::paths::Paths;
use crate::user_helper::UserSupervisor;
use crate::{admin, broker, keystore, listener};

/// Where the stop request comes from.
pub enum Stop {
    /// The service control manager, through the service's handler.
    Service(Receiver<()>),
    /// Ctrl+C in console mode.
    Console,
}

pub fn run(stop: Stop, session_changes: Receiver<()>) -> anyhow::Result<()> {
    tracing::info!(version = arc_build_info::VERSION, "host starts");
    let paths = Paths::locate()?;
    let config = HostConfig::load(&paths.config).context("host.toml")?;
    let key: Arc<dyn DeviceKey> = keystore::load_or_create(&paths)?;
    let computer_name = computer_name()?;
    let device_name = if config.display_name.is_empty() { computer_name.clone() } else { config.display_name.clone() };

    let runtime = tokio::runtime::Builder::new_multi_thread().worker_threads(2).enable_all().build()?;
    let stop = match stop {
        Stop::Service(stop) => stop,
        Stop::Console => {
            let (stop_tx, stop_rx) = crossbeam_channel::bounded(1);
            runtime.spawn(async move {
                if tokio::signal::ctrl_c().await.is_ok() {
                    let _ = stop_tx.send(());
                }
            });
            stop_rx
        }
    };

    let (connection_tx, connection_rx) = crossbeam_channel::unbounded();
    let certificate = arc_identity::tls::certified_key(key.clone(), &computer_name)?;
    runtime.block_on(listener::start(config.signaling_port, certificate, connection_tx.clone()))?;
    let broker = broker::start(
        runtime.handle(),
        BrokerHost {
            paths: paths.clone(),
            key: key.clone(),
            device_name: device_name.clone(),
            connections: connection_tx,
        },
    );
    runtime.spawn(admin::serve(Arc::new(AdminContext {
        paths: paths.clone(),
        key: key.clone(),
        device_name: device_name.clone(),
        broker: broker.clone(),
    })));

    let discovery = if config.advertise {
        let record = ServiceRecord {
            instance: device_name.clone(),
            computer_name: computer_name.clone(),
            port: config.signaling_port,
            key_id: key.fingerprint().short_id(),
            os: HostOs::Windows,
            mac_addresses: Vec::new(),
        };
        Some(Discovery::start(record)?)
    } else {
        None
    };

    let (notice_tx, notice_rx) = crossbeam_channel::unbounded();
    let settings = AgentSettings {
        log_dir: paths.logs.clone(),
        openh264: config.openh264(),
        microphone_endpoint: config.microphone_endpoint(),
    };
    let supervisor = Supervisor::start(settings, notice_tx, session_changes)?;
    let (user_notice_tx, user_notice_rx) = crossbeam_channel::unbounded();
    let user_supervisor = UserSupervisor::start(user_notice_tx)?;
    let (console_outcome_tx, console_outcomes) = crossbeam_channel::unbounded();
    let console = ConsoleSignIn::start(runtime.handle(), console_outcome_tx);

    let host = HostLoop::new(
        paths,
        config,
        key,
        device_name,
        Channels {
            agent: supervisor.commands(),
            media: supervisor.media(),
            user: user_supervisor.commands(),
            broker,
            console,
            console_outcomes,
        },
    )?;
    host.run(&stop, &connection_rx, &notice_rx, &user_notice_rx);

    user_supervisor.stop();
    supervisor.stop();
    if let Some(discovery) = discovery {
        discovery.stop();
    }
    runtime.shutdown_timeout(Duration::from_secs(2));
    tracing::info!("host stopped");
    Ok(())
}

/// DNS host name of this computer, for the certificate and the `.local` name.
fn computer_name() -> anyhow::Result<String> {
    let mut size = 0u32;
    let _ = unsafe { GetComputerNameExW(ComputerNameDnsHostname, None, &mut size) };
    let mut buffer = vec![0u16; size as usize];
    unsafe { GetComputerNameExW(ComputerNameDnsHostname, Some(PWSTR(buffer.as_mut_ptr())), &mut size)? };
    Ok(String::from_utf16_lossy(&buffer[..size as usize]))
}
