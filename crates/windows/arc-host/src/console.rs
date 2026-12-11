// SPDX-License-Identifier: MPL-2.0

//! Sign-in at the host's sign-in and lock screens, design document 06.
//!
//! The DesktopArc credential provider runs inside LogonUI while the sign-in
//! or lock screen shows and connects to the service's pipe. A request of the
//! session that owns input goes to the provider of the console session,
//! which signs the account in and answers with the result. No provider of
//! the console session means that neither screen shows.

use std::collections::HashMap;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use anyhow::{Context, bail};
use arc_ipc_win::console::{PIPE_NAME, ProviderMessage, ServiceMessage};
use arc_ipc_win::security::SecurityDescriptor;
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader, Lines, ReadHalf, WriteHalf};
use tokio::net::windows::named_pipe::{NamedPipeServer, ServerOptions};
use tokio::runtime::Handle;
use tokio::sync::mpsc;

/// How long the provider gets to sign the account in.
const ANSWER_TIMEOUT: Duration = Duration::from_secs(60);

/// A request of the client with this ID for the Windows session that shows the console.
pub struct Request {
    pub client: u32,
    pub session: u32,
    pub user_name: String,
    pub password: String,
}

pub struct Outcome {
    pub client: u32,
    pub signed_in: bool,
    pub message: String,
}

/// Passes requests to the pipe server on the runtime.
pub struct ConsoleSignIn {
    requests: mpsc::UnboundedSender<Request>,
}

impl ConsoleSignIn {
    /// Starts the pipe server, which sends each request's outcome to `outcomes`.
    pub fn start(runtime: &Handle, outcomes: crossbeam_channel::Sender<Outcome>) -> ConsoleSignIn {
        let (requests, queued) = mpsc::unbounded_channel();
        runtime.spawn(serve(queued, outcomes));
        ConsoleSignIn { requests }
    }

    pub fn request(&self, request: Request) {
        let _ = self.requests.send(request);
    }
}

/// The connected providers by Windows session.
type Providers = Arc<Mutex<HashMap<u32, mpsc::UnboundedSender<Request>>>>;

async fn serve(mut requests: mpsc::UnboundedReceiver<Request>, outcomes: crossbeam_channel::Sender<Outcome>) {
    let providers = Providers::default();
    tokio::spawn(accept(providers.clone(), outcomes.clone()));
    while let Some(request) = requests.recv().await {
        let provider = providers.lock().expect("the provider map is not poisoned").get(&request.session).cloned();
        let unsent = match provider {
            Some(provider) => provider.send(request).err().map(|error| error.0),
            None => Some(request),
        };
        if let Some(request) = unsent {
            let _ = outcomes.send(Outcome {
                client: request.client,
                signed_in: false,
                message: "the remote computer shows neither its sign-in screen nor its lock screen".into(),
            });
        }
    }
}

async fn accept(providers: Providers, outcomes: crossbeam_channel::Sender<Outcome>) {
    let mut server = match create(true) {
        Ok(server) => server,
        Err(error) => {
            tracing::warn!(%error, "no pipe for the credential provider");
            return;
        }
    };
    loop {
        if let Err(error) = server.connect().await {
            tracing::warn!(%error, "credential provider connection failed");
            continue;
        }
        let next = match create(false) {
            Ok(next) => next,
            Err(error) => {
                tracing::warn!(%error, "the credential provider's pipe stops");
                return;
            }
        };
        let connected = std::mem::replace(&mut server, next);
        tokio::spawn(provider(connected, providers.clone(), outcomes.clone()));
    }
}

fn create(first: bool) -> std::io::Result<NamedPipeServer> {
    let descriptor = SecurityDescriptor::system_only().map_err(std::io::Error::other)?;
    let mut options = ServerOptions::new();
    options.first_pipe_instance(first).reject_remote_clients(true);
    unsafe { options.create_with_security_attributes_raw(PIPE_NAME, descriptor.attributes() as *mut _) }
}

/// Serves one provider until LogonUI unloads it.
async fn provider(pipe: NamedPipeServer, providers: Providers, outcomes: crossbeam_channel::Sender<Outcome>) {
    let (reader, mut writer) = tokio::io::split(pipe);
    let mut lines = BufReader::new(reader).lines();
    let session = match lines.next_line().await.map(|line| line.map(|line| serde_json::from_str(&line))) {
        Ok(Some(Ok(ProviderMessage::Ready { session }))) => session,
        _ => {
            tracing::warn!("the credential provider did not name its session");
            return;
        }
    };
    let (sender, mut queued) = mpsc::unbounded_channel();
    providers.lock().expect("the provider map is not poisoned").insert(session, sender.clone());
    tracing::debug!(session, "credential provider connected");
    loop {
        tokio::select! {
            line = lines.next_line() => match line {
                Ok(Some(line)) => tracing::warn!(line, "unexpected message from the credential provider"),
                _ => break,
            },
            Some(request) = queued.recv() => {
                let (signed_in, message) = sign_in(&mut writer, &mut lines, request.user_name, request.password)
                    .await
                    .unwrap_or_else(|error| (false, format!("{error:#}")));
                let _ = outcomes.send(Outcome { client: request.client, signed_in, message });
            }
        }
    }
    let mut providers = providers.lock().expect("the provider map is not poisoned");
    if providers.get(&session).is_some_and(|current| current.same_channel(&sender)) {
        providers.remove(&session);
    }
    tracing::debug!(session, "credential provider disconnected");
}

async fn sign_in(
    writer: &mut WriteHalf<NamedPipeServer>,
    lines: &mut Lines<BufReader<ReadHalf<NamedPipeServer>>>,
    user_name: String,
    password: String,
) -> anyhow::Result<(bool, String)> {
    let mut line = serde_json::to_string(&ServiceMessage::SignIn { user_name, password })?;
    line.push('\n');
    writer.write_all(line.as_bytes()).await?;
    let answer = tokio::time::timeout(ANSWER_TIMEOUT, lines.next_line())
        .await
        .context("the sign-in screen did not answer in time")??
        .context("the sign-in screen closed before it answered")?;
    match serde_json::from_str(&answer)? {
        ProviderMessage::Result { signed_in, message } => Ok((signed_in, message)),
        ProviderMessage::Ready { .. } => bail!("the credential provider sent a second ready message"),
    }
}
