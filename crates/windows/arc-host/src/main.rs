// SPDX-License-Identifier: MPL-2.0

//! arc-host, the DesktopArc service of Windows hosts, design document 04.
//!
//! The service runs as LocalSystem in session 0. It owns the direct-mode
//! listener, local network advertising, the WebRTC transport, sign-in, the
//! VDD device, and the audit log, and it supervises one arc-agent in the
//! active console session. Setup calls the same binary to install and
//! uninstall the service and its system changes, design document 14.

mod admin;
mod agent;
mod audit;
mod auth;
mod broker;
mod com;
mod config;
mod connection;
mod console;
mod discovery;
mod displays;
mod firewall;
mod gamepads;
mod host_loop;
mod install;
mod keystore;
mod listener;
mod paths;
mod process;
mod proxy;
mod runtime;
mod service;
mod user_helper;

use std::path::PathBuf;

use clap::{Parser, Subcommand};
use tracing_appender::non_blocking::WorkerGuard;

use crate::install::{InstallOptions, VddPackage};
use crate::paths::Paths;

#[derive(Parser, Debug)]
#[command(name = "arc-host", version = arc_build_info::VERSION, about = "DesktopArc host service")]
struct Args {
    #[command(subcommand)]
    command: Command,
}

#[derive(Subcommand, Debug)]
enum Command {
    /// Runs as the Windows service. The service control manager starts this.
    Run,
    /// Runs the host in this console until Ctrl+C. Needs the SYSTEM account,
    /// because the agent starts in the console session.
    Console,
    /// Installs the service, the firewall rules, the SAS policy, and
    /// optionally VDD and the credential provider.
    Install {
        /// Leaves VDD out and removes a VDD that DesktopArc installed before.
        #[arg(long)]
        no_vdd: bool,
        /// Turns local network advertising off in the host settings.
        #[arg(long)]
        no_advertise: bool,
        /// Directory of the bundled VDD driver package.
        #[arg(long, required_unless_present = "no_vdd")]
        vdd_package: Option<PathBuf>,
        /// Pinned SHA-256 of the VDD driver package in hex.
        #[arg(long, required_unless_present = "no_vdd")]
        vdd_sha256: Option<String>,
        /// Registers the credential provider, so sessions can sign accounts
        /// in at this computer's sign-in and lock screens.
        #[arg(long)]
        console_sign_in: bool,
    },
    /// Reverses every step of `install`.
    Uninstall,
    /// Adds or removes VDD after installation, for the host settings.
    Vdd {
        #[command(subcommand)]
        action: VddAction,
    },
    /// Turns VDD off so Windows brings the physical monitors back. The
    /// service restores the saved layout the next time it starts.
    RestoreDisplays,
    /// Adds the host to an account on a broker, design document 19. Without
    /// a token it shows a code to approve on the broker's page. Needs an
    /// elevated console and the running service.
    Enroll {
        /// The broker, such as `https://broker.example.com`, with
        /// `#sha256=<hex>` for a self-signed certificate.
        url: String,
        /// Enrollment token from the account's web page, for installations
        /// without anyone present.
        #[arg(long)]
        token: Option<String>,
    },
    /// Clears the account from the host settings. The device record stays on
    /// the broker until it is removed on the account's web page.
    Leave,
}

#[derive(Subcommand, Debug)]
enum VddAction {
    Add {
        /// Directory of the VDD driver package.
        #[arg(long)]
        package: PathBuf,
        /// Pinned SHA-256 of the package in hex.
        #[arg(long)]
        sha256: String,
    },
    Remove,
}

fn main() -> anyhow::Result<()> {
    let args = Args::parse();
    let paths = Paths::locate()?;
    match args.command {
        Command::Run => {
            paths.prepare()?;
            let _log_guard = log_to_file(&paths);
            service::dispatch()
        }
        Command::Console => {
            paths.prepare()?;
            log_to_stderr();
            runtime::run(runtime::Stop::Console, crossbeam_channel::never())
        }
        Command::Install { no_vdd, no_advertise, vdd_package, vdd_sha256, console_sign_in } => {
            log_to_stderr();
            let vdd = match (no_vdd, vdd_package, vdd_sha256) {
                (false, Some(directory), Some(sha256)) => Some(VddPackage { directory, sha256 }),
                _ => None,
            };
            install::install(&paths, &InstallOptions { vdd, advertise: !no_advertise, console_sign_in })
        }
        Command::Uninstall => {
            log_to_stderr();
            install::uninstall(&paths)
        }
        Command::Vdd { action } => {
            log_to_stderr();
            match action {
                VddAction::Add { package, sha256 } => {
                    install::add_vdd(&paths, &VddPackage { directory: package, sha256 })
                }
                VddAction::Remove => install::remove_vdd_command(&paths),
            }
        }
        Command::RestoreDisplays => {
            log_to_stderr();
            displays::turn_off_vdd()?;
            tracing::info!("VDD is off, the service restores the saved layout when it starts");
            Ok(())
        }
        Command::Enroll { url, token } => {
            log_to_stderr();
            admin::request(admin::AdminRequest::Enroll { broker: url, token })
        }
        Command::Leave => {
            log_to_stderr();
            admin::request(admin::AdminRequest::Leave)
        }
    }
}

fn log_to_file(paths: &Paths) -> WorkerGuard {
    let appender = tracing_appender::rolling::daily(&paths.logs, "arc-host.log");
    let (writer, guard) = tracing_appender::non_blocking(appender);
    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_env("DESKTOPARC_LOG")
                .unwrap_or_else(|_| arc_transport::DEFAULT_LOG_FILTER.into()),
        )
        .with_writer(writer)
        .with_ansi(false)
        .init();
    log_panics();
    guard
}

fn log_to_stderr() {
    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_env("DESKTOPARC_LOG")
                .unwrap_or_else(|_| arc_transport::DEFAULT_LOG_FILTER.into()),
        )
        .with_writer(std::io::stderr)
        .init();
}

/// Logs a panic in any thread, which the service's missing console would lose.
fn log_panics() {
    let default_hook = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |info| {
        tracing::error!(thread = std::thread::current().name().unwrap_or("unnamed"), "{info}");
        default_hook(info);
    }));
}
