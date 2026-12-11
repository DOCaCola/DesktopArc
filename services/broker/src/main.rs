// SPDX-License-Identifier: MPL-2.0

use std::io::{BufRead, IsTerminal};
use std::path::{Path, PathBuf};

use anyhow::{Context, bail};
use arc_broker::config::Config;
use arc_broker::store::Store;
use arc_broker::{certificate_fingerprint, unix_now};
use clap::{Parser, Subcommand};

/// The DesktopArc broker.
#[derive(Parser)]
struct Cli {
    /// The TOML configuration.
    #[arg(long, default_value = "broker.toml")]
    config: PathBuf,
    #[command(subcommand)]
    command: Command,
}

#[derive(Subcommand)]
enum Command {
    /// Runs the broker.
    Serve,
    #[command(subcommand)]
    Account(AccountCommand),
    #[command(subcommand)]
    Device(DeviceCommand),
    /// Writes a self-signed certificate and its key as PEM files and prints
    /// the fingerprint that devices pin.
    Certificate {
        /// A DNS name or IP address of the broker. Repeat for more names.
        #[arg(long = "name", required = true)]
        names: Vec<String>,
        #[arg(long)]
        certificate: PathBuf,
        #[arg(long)]
        key: PathBuf,
    },
}

#[derive(Subcommand)]
enum AccountCommand {
    /// Creates an account. Asks for the password without showing it, or
    /// reads it from the first line of the standard input when that is no
    /// terminal.
    Add {
        #[arg(long)]
        email: String,
        /// The display name, which hosts show for the account's people.
        #[arg(long)]
        name: String,
    },
    /// Lists the accounts and their devices.
    List,
}

#[derive(Subcommand)]
enum DeviceCommand {
    /// Removes a device from its account. A running broker closes the
    /// device's connection and updates the account's clients within seconds.
    Remove { device_id: String },
}

fn open_store(config: &Path) -> anyhow::Result<Store> {
    let config = Config::load(config)?;
    Store::open(&config.database).with_context(|| format!("opening {}", config.database.display()))
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    tracing_subscriber::fmt()
        .with_env_filter(tracing_subscriber::EnvFilter::try_from_default_env().unwrap_or_else(|_| "info".into()))
        .init();
    let cli = Cli::parse();
    match cli.command {
        Command::Serve => arc_broker::serve(Config::load(&cli.config)?).await?,
        Command::Account(AccountCommand::Add { email, name }) => {
            let store = open_store(&cli.config)?;
            let password = if std::io::stdin().is_terminal() {
                rpassword::prompt_password("Password: ")?
            } else {
                let mut line = String::new();
                std::io::stdin().lock().read_line(&mut line)?;
                line.trim_end_matches(['\r', '\n']).to_string()
            };
            if password.chars().count() < 10 {
                bail!("the password needs at least 10 characters");
            }
            let account = store
                .add_account(&email, &name, &password, unix_now())?
                .context("an account has this email address")?;
            println!("added account {} ({})", account.email, account.display_name);
        }
        Command::Account(AccountCommand::List) => {
            let store = open_store(&cli.config)?;
            for account in store.accounts()? {
                println!("{} ({})", account.email, account.display_name);
                for device in store.devices(account.id)? {
                    println!("  {} {:?} {} on {}", device.device_id, device.role, device.name, device.platform);
                }
            }
        }
        Command::Device(DeviceCommand::Remove { device_id }) => {
            let store = open_store(&cli.config)?;
            let device = store.remove_device_announced(&device_id)?.context("no device has this ID")?;
            println!("removed {} ({})", device.device_id, device.name);
        }
        Command::Certificate { names, certificate, key } => {
            let generated = rcgen::generate_simple_self_signed(names)?;
            std::fs::write(&certificate, generated.cert.pem())?;
            std::fs::write(&key, generated.key_pair.serialize_pem())?;
            println!("certificate SHA-256 {}", certificate_fingerprint(generated.cert.der()));
        }
    }
    Ok(())
}
