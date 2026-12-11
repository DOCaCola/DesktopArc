// SPDX-License-Identifier: MPL-2.0

//! The host's admin pipe, design document 19. `arc-host broker enroll` and
//! `arc-host broker leave` use it to add the host to an account and to take
//! it out again. Only SYSTEM can use the host key, so enrollment runs in the
//! service. The pipe admits SYSTEM and administrators, and carries one JSON
//! request per connection and JSON replies, one per line.

use std::sync::Arc;

use anyhow::{Context, bail};
use arc_broker_link::BrokerAddress;
use arc_broker_link::enroll::{self, Device};
use arc_broker_proto::DeviceRole;
use arc_identity::DeviceKey;
use arc_ipc_win::security::SecurityDescriptor;
use serde::{Deserialize, Serialize};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::windows::named_pipe::{ClientOptions, NamedPipeServer, ServerOptions};
use tokio::sync::mpsc;

use crate::broker::{BrokerHandle, PLATFORM};
use crate::config::HostConfig;
use crate::paths::Paths;

pub const PIPE_NAME: &str = r"\\.\pipe\DesktopArcHostAdmin";

/// Full access for SYSTEM and administrators.
const PIPE_SDDL: &str = "D:P(A;;GA;;;SY)(A;;GA;;;BA)";

#[derive(Debug, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum AdminRequest {
    /// Enrolls with a token from the account's web page, or without one
    /// through a code the user approves.
    Enroll { broker: String, token: Option<String> },
    /// Clears the account from the host settings.
    Leave,
}

#[derive(Debug, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum AdminReply {
    /// The code the user approves on the broker's page.
    Code {
        user_code: String,
        verification_uri: String,
        verification_uri_complete: String,
        expires_in: u32,
    },
    Enrolled {
        email: String,
        display_name: String,
        device_id: String,
    },
    Left,
    Failed {
        message: String,
    },
}

/// What the admin pipe needs from the host.
pub struct AdminContext {
    pub paths: Paths,
    pub key: Arc<dyn DeviceKey>,
    pub device_name: String,
    pub broker: BrokerHandle,
}

/// Accepts admin connections until the runtime shuts down.
pub async fn serve(context: Arc<AdminContext>) {
    let mut server = match create(true) {
        Ok(server) => server,
        Err(error) => {
            tracing::warn!(%error, "no admin pipe");
            return;
        }
    };
    loop {
        if let Err(error) = server.connect().await {
            tracing::warn!(%error, "admin pipe connection failed");
            continue;
        }
        let next = match create(false) {
            Ok(next) => next,
            Err(error) => {
                tracing::warn!(%error, "the admin pipe stops");
                return;
            }
        };
        let connected = std::mem::replace(&mut server, next);
        let context = context.clone();
        tokio::spawn(async move {
            if let Err(error) = handle(connected, &context).await {
                tracing::warn!("admin request failed: {error:#}");
            }
        });
    }
}

fn create(first: bool) -> std::io::Result<NamedPipeServer> {
    let descriptor = SecurityDescriptor::from_sddl(PIPE_SDDL).map_err(std::io::Error::other)?;
    let mut options = ServerOptions::new();
    options.first_pipe_instance(first).reject_remote_clients(true);
    unsafe { options.create_with_security_attributes_raw(PIPE_NAME, descriptor.attributes() as *mut _) }
}

async fn handle(pipe: NamedPipeServer, context: &AdminContext) -> anyhow::Result<()> {
    let (reader, mut writer) = tokio::io::split(pipe);
    let line = BufReader::new(reader).lines().next_line().await?.context("the admin client sent no request")?;
    let request: AdminRequest = serde_json::from_str(&line)?;
    let (replies, mut queued) = mpsc::unbounded_channel();
    let work = async move {
        let reply = match request {
            AdminRequest::Enroll { broker, token } => enroll(context, broker, token, &replies).await,
            AdminRequest::Leave => leave(context),
        };
        let reply = reply.unwrap_or_else(|error| AdminReply::Failed { message: format!("{error:#}") });
        let _ = replies.send(reply);
    };
    let write = async {
        while let Some(reply) = queued.recv().await {
            let mut line = serde_json::to_string(&reply)?;
            line.push('\n');
            writer.write_all(line.as_bytes()).await?;
        }
        writer.shutdown().await?;
        anyhow::Ok(())
    };
    let ((), written) = tokio::join!(work, write);
    written
}

async fn enroll(
    context: &AdminContext,
    broker: String,
    token: Option<String>,
    replies: &mpsc::UnboundedSender<AdminReply>,
) -> anyhow::Result<AdminReply> {
    let address = BrokerAddress::parse(&broker)?;
    let mut lookup = HostConfig::load(&context.paths.config)?;
    lookup.broker_url = broker.clone();
    let proxy = tokio::task::spawn_blocking(move || crate::proxy::for_broker(&lookup)).await?;
    let device = Device {
        key: context.key.clone(),
        role: DeviceRole::Host,
        name: context.device_name.clone(),
        platform: PLATFORM.into(),
    };
    tracing::info!(broker = address.origin(), with_token = token.is_some(), "enrolling in an account");
    let enrolled = match token {
        Some(token) => enroll::with_token(&address, proxy.as_deref(), &device, &token).await?,
        None => {
            enroll::with_device_code(&address, proxy.as_deref(), &device, |code| {
                let _ = replies.send(AdminReply::Code {
                    user_code: code.user_code.clone(),
                    verification_uri: code.verification_uri.clone(),
                    verification_uri_complete: code.verification_uri_complete.clone(),
                    expires_in: code.expires_in,
                });
            })
            .await?
        }
    };
    // Read the settings again, since someone may have changed them while the user approved.
    let mut config = HostConfig::load(&context.paths.config)?;
    config.broker_url = broker;
    config.broker_device_id = enrolled.device_id.clone();
    config.broker_account = enrolled.account.email.clone();
    config.save(&context.paths.config)?;
    context.broker.reconfigure();
    tracing::info!(account = enrolled.account.email, device_id = enrolled.device_id, "enrolled in an account");
    Ok(AdminReply::Enrolled {
        email: enrolled.account.email,
        display_name: enrolled.account.display_name,
        device_id: enrolled.device_id,
    })
}

fn leave(context: &AdminContext) -> anyhow::Result<AdminReply> {
    let mut config = HostConfig::load(&context.paths.config)?;
    tracing::info!(account = config.broker_account, "leaving the account");
    config.broker_url.clear();
    config.broker_device_id.clear();
    config.broker_account.clear();
    config.save(&context.paths.config)?;
    context.broker.reconfigure();
    Ok(AdminReply::Left)
}

/// Sends a request from the command line to the service and prints its replies.
pub fn request(request: AdminRequest) -> anyhow::Result<()> {
    let runtime = tokio::runtime::Builder::new_current_thread().enable_all().build()?;
    runtime.block_on(async {
        let pipe = ClientOptions::new()
            .open(PIPE_NAME)
            .context("the DesktopArc host service does not run, or this console is not elevated")?;
        let (reader, mut writer) = tokio::io::split(pipe);
        let mut line = serde_json::to_string(&request)?;
        line.push('\n');
        writer.write_all(line.as_bytes()).await?;
        let mut lines = BufReader::new(reader).lines();
        while let Some(line) = lines.next_line().await? {
            match serde_json::from_str::<AdminReply>(&line)? {
                AdminReply::Code { user_code, verification_uri, verification_uri_complete, expires_in } => {
                    println!("To add this host to your account, open {verification_uri_complete}");
                    println!("or open {verification_uri} and enter the code {user_code}.");
                    println!("The code expires in {} minutes. Waiting for approval...", expires_in.div_ceil(60));
                }
                AdminReply::Enrolled { email, display_name, device_id } => {
                    println!(
                        "This host now belongs to the account of {display_name} ({email}), device ID {device_id}."
                    );
                    return Ok(());
                }
                AdminReply::Left => {
                    println!("This host left its account. Remove it on the account's web page as well.");
                    return Ok(());
                }
                AdminReply::Failed { message } => bail!(message),
            }
        }
        bail!("the service closed the admin pipe without an answer")
    })
}
