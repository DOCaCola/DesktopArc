// SPDX-License-Identifier: MPL-2.0

//! The arc-user helper, design documents 04 and 16.
//!
//! The service starts it in the console session with the signed-in user's
//! token, so files from the client land with that user's permissions and
//! the service never opens user files itself. It runs the session's file
//! transfers and talks to the service over two pipes, as the agent does.

use std::fs::File;
use std::path::{Path, PathBuf};

use anyhow::Context;
use arc_files::{Direction as TransferDirection, FileTransfers, ReceivePolicy, TransferEvent, TransferId};
use arc_ipc_win::pipe::{self, Direction};
use arc_proto::Message;
use arc_proto::framing::{read_message, write_message};
use arc_proto::v1::user_command::Body as Command;
use arc_proto::v1::user_event::Body as Event;
use arc_proto::v1::{
    FileRefusal, FileTransferReport, FileTransferStage, UserCommand, UserEvent, UserFilePolicy, UserReady,
};
use clap::Parser;
use windows::Win32::System::Com::CoTaskMemFree;
use windows::Win32::System::RemoteDesktop::ProcessIdToSessionId;
use windows::Win32::System::Threading::GetCurrentProcessId;
use windows::Win32::UI::Shell::{FOLDERID_Downloads, FOLDERID_LocalAppData, KF_FLAG_DEFAULT, SHGetKnownFolderPath};
use windows::core::GUID;

#[derive(Parser, Debug)]
#[command(name = "arc-user", about = "DesktopArc user helper, started by the arc-host service")]
struct Args {
    /// Pipe on which the service sends commands.
    #[arg(long)]
    command_pipe: String,
    /// Pipe on which the helper sends events.
    #[arg(long)]
    event_pipe: String,
    /// Process ID of the service, checked on both pipes.
    #[arg(long)]
    service_pid: u32,
}

fn main() -> anyhow::Result<()> {
    let args = Args::parse();
    let log_dir = known_folder(&FOLDERID_LocalAppData)?.join("DesktopArc").join("logs");
    let appender = tracing_appender::rolling::daily(&log_dir, "arc-user.log");
    let (writer, _log_guard) = tracing_appender::non_blocking(appender);
    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_env("DESKTOPARC_LOG").unwrap_or_else(|_| "info".into()),
        )
        .with_writer(writer)
        .with_ansi(false)
        .init();

    let mut commands = pipe::connect(&args.command_pipe, Direction::ToAgent, args.service_pid)?;
    let events = pipe::connect(&args.event_pipe, Direction::ToService, args.service_pid)?;
    let folder = known_folder(&FOLDERID_Downloads).context("the Downloads folder")?.join("DesktopArc");
    let mut session_id = 0u32;
    unsafe { ProcessIdToSessionId(GetCurrentProcessId(), &mut session_id)? };
    tracing::info!(pid = std::process::id(), session_id, "user helper connected to the service");

    let mut helper = Helper { folder, transfers: FileTransfers::new(not_allowed_yet()), events };
    helper.send(Event::Ready(UserReady { session_id, process_id: std::process::id() }))?;
    while let Some(command) = read_message::<_, UserCommand>(&mut commands)? {
        let Some(command) = command.body else {
            continue;
        };
        if !helper.handle(command)? {
            break;
        }
    }
    // Deletes the file that was still arriving.
    helper.transfers.connection_lost();
    tracing::info!("user helper stops");
    Ok(())
}

struct Helper {
    /// Where received files go.
    folder: PathBuf,
    transfers: FileTransfers,
    events: File,
}

impl Helper {
    /// Returns false when the helper shuts down.
    fn handle(&mut self, command: Command) -> anyhow::Result<bool> {
        match command {
            Command::FilePolicy(policy) => self.transfers.set_policy(receive_policy(policy, &self.folder)),
            Command::Files(data) => match self.transfers.peer_message(&data) {
                Ok(events) => self.forward(events)?,
                Err(error) => tracing::warn!(%error, "a files channel message does not decode"),
            },
            Command::CancelFiles(message) => {
                let events = self.transfers.cancel_all(&message);
                self.forward(events)?;
            }
            Command::SessionEnded(_) => {
                let events = self.transfers.connection_lost();
                self.forward(events)?;
                self.transfers = FileTransfers::new(not_allowed_yet());
            }
            Command::Shutdown(_) => return Ok(false),
        }
        Ok(true)
    }

    /// Sends files channel messages to the service and reports how
    /// transfers start and end, for the audit log.
    fn forward(&mut self, events: Vec<TransferEvent>) -> anyhow::Result<()> {
        for event in events {
            let report = match event {
                TransferEvent::Send(message) => {
                    self.send(Event::Files(message.encode_to_vec()))?;
                    continue;
                }
                TransferEvent::Progress { .. } => continue,
                TransferEvent::Unavailable { request, message } => {
                    tracing::info!(request, %message, "files on the client's clipboard are unavailable");
                    continue;
                }
                TransferEvent::Started { id, names, total_bytes, skipped, .. } => {
                    tracing::info!(
                        ?id,
                        items = names.len(),
                        total_bytes,
                        skipped_links = skipped.len(),
                        "transfer started"
                    );
                    report(id, FileTransferStage::Started, names.len() as u32, total_bytes, String::new())
                }
                TransferEvent::Finished { id, .. } => {
                    tracing::info!(?id, "transfer finished");
                    report(id, FileTransferStage::Finished, 0, 0, String::new())
                }
                TransferEvent::Cancelled { id } => {
                    tracing::info!(?id, "transfer cancelled");
                    report(id, FileTransferStage::Cancelled, 0, 0, String::new())
                }
                TransferEvent::Failed { id, message } => {
                    tracing::warn!(?id, %message, "transfer failed");
                    report(id, FileTransferStage::Failed, 0, 0, message)
                }
            };
            self.send(Event::Report(report))?;
        }
        Ok(())
    }

    fn send(&mut self, body: Event) -> anyhow::Result<()> {
        write_message(&mut self.events, &UserEvent { body: Some(body) }).context("event pipe")?;
        Ok(())
    }
}

fn report(
    id: TransferId,
    stage: FileTransferStage,
    items: u32,
    total_bytes: u64,
    message: String,
) -> FileTransferReport {
    FileTransferReport {
        sending: id.direction == TransferDirection::Sending,
        transfer: id.number,
        stage: stage as i32,
        items,
        total_bytes,
        message,
    }
}

fn receive_policy(policy: UserFilePolicy, folder: &Path) -> ReceivePolicy {
    if policy.allowed {
        ReceivePolicy::Allowed { folder: folder.to_path_buf(), max_bytes: policy.max_bytes }
    } else {
        ReceivePolicy::Refused { reason: policy.refusal(), message: policy.message }
    }
}

/// Offers wait for the service's policy, which it sends after each sign-in.
fn not_allowed_yet() -> ReceivePolicy {
    ReceivePolicy::Refused {
        reason: FileRefusal::NotPermitted,
        message: "the host has not allowed file transfer for this session".into(),
    }
}

fn known_folder(id: &GUID) -> anyhow::Result<PathBuf> {
    let path = unsafe { SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, None)? };
    let text = unsafe { path.to_string() };
    unsafe { CoTaskMemFree(Some(path.0.cast_const().cast())) };
    Ok(PathBuf::from(text?))
}
