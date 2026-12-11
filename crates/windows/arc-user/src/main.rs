// SPDX-License-Identifier: MPL-2.0

//! The arc-user helper, design documents 04 and 16.
//!
//! The service starts it in the console session with the signed-in user's
//! token, so files from the client land with that user's permissions and
//! the service never opens user files itself. It runs the session's file
//! transfers and talks to the service over two pipes, as the agent does.
//!
//! While the client may receive files, the helper puts an entry for it in
//! File Explorer's Send to menu. The entry starts `arc-user send` with the
//! chosen files, which hands them to the running helper on its send pipe.
//!
//! The helper also watches the clipboard for copied files, which it lists
//! for the agent's clipboard offer and serves to the client on request.
//!
//! Attended requests from clients appear in a dialog of the helper, since
//! it runs on the desktop of the person the request asks.
//!
//! Files the client copied go on the clipboard as virtual files, and each
//! file comes from the client when an app pastes it.

#![windows_subsystem = "windows"]

mod approval;
mod clipboard;
mod paste;
mod send_to;

use std::collections::HashMap;
use std::fs::File;
use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
use std::path::{Path, PathBuf};

use anyhow::Context;
use arc_files::{Direction as TransferDirection, FileTransfers, ReceivePolicy, TransferEvent, TransferId};
use arc_ipc_win::pipe::{self, Direction, RequestPipe};
use arc_ipc_win::security::{SecurityDescriptor, token_user_sid};
use arc_proto::Message;
use arc_proto::framing::{read_message, write_message};
use arc_proto::v1::user_command::Body as Command;
use arc_proto::v1::user_event::Body as Event;
use arc_proto::v1::{
    ApprovalReply, ClipboardFileList, ClipboardFiles, FileList, FileRefusal, FileTransferReport, FileTransferStage,
    SendFilesReply, SendFilesRequest, UserCommand, UserEvent, UserFilePolicy, UserReady,
};
use clap::{Parser, Subcommand};
use crossbeam_channel::{Receiver, Sender, select};
use windows::Win32::Foundation::HANDLE;
use windows::Win32::Security::TOKEN_QUERY;
use windows::Win32::System::Com::{COINIT_APARTMENTTHREADED, CoInitializeEx, CoTaskMemFree};
use windows::Win32::System::RemoteDesktop::ProcessIdToSessionId;
use windows::Win32::System::Threading::{GetCurrentProcess, GetCurrentProcessId, OpenProcessToken};
use windows::Win32::UI::Shell::{FOLDERID_Downloads, FOLDERID_LocalAppData, KF_FLAG_DEFAULT, SHGetKnownFolderPath};
use windows::Win32::UI::WindowsAndMessaging::{MB_ICONWARNING, MB_OK, MessageBoxW};
use windows::core::{GUID, HSTRING};

use crate::approval::ApprovalDialog;
use crate::send_to::SendTo;

#[derive(Parser, Debug)]
#[command(name = "arc-user", about = "DesktopArc user helper")]
struct Args {
    #[command(subcommand)]
    mode: Mode,
}

#[derive(Subcommand, Debug)]
enum Mode {
    /// Runs the helper, as the arc-host service does.
    Serve {
        /// Pipe on which the service sends commands.
        #[arg(long)]
        command_pipe: String,
        /// Pipe on which the helper sends events.
        #[arg(long)]
        event_pipe: String,
        /// Process ID of the service, checked on both pipes.
        #[arg(long)]
        service_pid: u32,
    },
    /// Sends files to the connected client, from the Send to menu.
    Send {
        /// Process ID of the running helper.
        #[arg(long)]
        helper_pid: u32,
        #[arg(required = true)]
        paths: Vec<PathBuf>,
    },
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
    log_panics();
    match args.mode {
        Mode::Serve { command_pipe, event_pipe, service_pid } => serve(&command_pipe, &event_pipe, service_pid),
        Mode::Send { helper_pid, paths } => {
            if let Err(error) = request_send(helper_pid, &paths) {
                tracing::warn!("sending files failed: {error:#}");
                let text = HSTRING::from(format!("The files were not sent.\n\n{error:#}"));
                unsafe { MessageBoxW(None, &text, &HSTRING::from("DesktopArc"), MB_OK | MB_ICONWARNING) };
            }
            Ok(())
        }
    }
}

fn serve(command_pipe: &str, event_pipe: &str, service_pid: u32) -> anyhow::Result<()> {
    unsafe { CoInitializeEx(None, COINIT_APARTMENTTHREADED).ok()? };
    let commands = pipe::connect(command_pipe, Direction::ToAgent, service_pid)?;
    let events = pipe::connect(event_pipe, Direction::ToService, service_pid)?;
    let folder = known_folder(&FOLDERID_Downloads).context("the Downloads folder")?.join("DesktopArc");
    let clipboard_folder = known_folder(&FOLDERID_LocalAppData)?.join("DesktopArc").join("Clipboard");
    delete_clipboard_files(&clipboard_folder);
    let mut session_id = 0u32;
    unsafe { ProcessIdToSessionId(GetCurrentProcessId(), &mut session_id)? };
    tracing::info!(pid = std::process::id(), session_id, "user helper connected to the service");

    let send_pipe =
        RequestPipe::create(&send_pipe_name(std::process::id()), &own_account_only()?).context("the send pipe")?;
    let commands = read_commands(commands);
    let requests = serve_send_requests(send_pipe);
    let copies = clipboard::watch().context("the clipboard watcher")?;
    let (entry_requests, pastes) = crossbeam_channel::unbounded();
    let paste = paste::start(entry_requests).context("the paste thread")?;
    let (approval_replies, replies) = crossbeam_channel::unbounded();
    let mut helper = Helper {
        folder,
        clipboard_folder,
        transfers: FileTransfers::new(not_allowed_yet()),
        events,
        send_to: SendTo::new()?,
        approval: None,
        approval_replies,
        paste,
        next_request: 0,
        entry_replies: HashMap::new(),
        requested_transfers: HashMap::new(),
    };
    helper.send(Event::Ready(UserReady { session_id, process_id: std::process::id() }))?;
    loop {
        select! {
            recv(commands) -> command => match command {
                Ok(command) => {
                    if !helper.handle(command)? {
                        break;
                    }
                }
                Err(_) => break,
            },
            recv(requests) -> request => {
                if let Ok(request) = request {
                    let error = helper.send_files(&request.paths)?;
                    let _ = request.reply.send(error);
                }
            },
            recv(copies) -> files => {
                if let Ok(files) = files {
                    helper.send(Event::CopiedFiles(files))?;
                }
            },
            recv(replies) -> reply => {
                if let Ok(reply) = reply {
                    helper.approval_replied(reply)?;
                }
            },
            recv(pastes) -> request => {
                if let Ok(request) = request {
                    helper.request_entry(request)?;
                }
            }
        }
    }
    // Deletes the file that was still arriving.
    helper.transfers.connection_lost();
    // A paste that waits for a file fails, so the paste thread can stop.
    helper.entry_replies.clear();
    helper.paste.stop();
    helper.send_to.show(None);
    tracing::info!("user helper stops");
    Ok(())
}

/// Reads the service's commands on their own thread. The channel closes
/// when the service closes the pipe.
fn read_commands(mut pipe: File) -> Receiver<Command> {
    let (sender, receiver) = crossbeam_channel::unbounded();
    std::thread::spawn(move || {
        loop {
            match read_message::<_, UserCommand>(&mut pipe) {
                Ok(Some(command)) => {
                    if let Some(body) = command.body
                        && sender.send(body).is_err()
                    {
                        return;
                    }
                }
                Ok(None) => return,
                Err(error) => {
                    tracing::warn!(%error, "command pipe failed");
                    return;
                }
            }
        }
    });
    receiver
}

/// Files from the Send to menu, with the channel for the answer.
struct SendRequest {
    paths: Vec<PathBuf>,
    /// Why the transfer did not start, empty when it started.
    reply: Sender<String>,
}

/// Takes one request after another from `arc-user send` processes and
/// waits for the helper's answer to each.
fn serve_send_requests(pipe: RequestPipe) -> Receiver<SendRequest> {
    let (sender, receiver) = crossbeam_channel::unbounded();
    std::thread::spawn(move || {
        loop {
            let mut connection = match pipe.accept() {
                Ok(connection) => connection,
                Err(error) => {
                    tracing::warn!(%error, "the send pipe failed");
                    return;
                }
            };
            let request = match read_message::<_, SendFilesRequest>(&mut connection) {
                Ok(Some(request)) => request,
                Ok(None) => continue,
                Err(error) => {
                    tracing::warn!(%error, "a send request does not decode");
                    continue;
                }
            };
            let (reply, answer) = crossbeam_channel::bounded(1);
            let paths = request.paths.into_iter().map(PathBuf::from).collect();
            if sender.send(SendRequest { paths, reply }).is_err() {
                return;
            }
            let error = answer.recv().unwrap_or_else(|_| "the DesktopArc helper stopped".into());
            if let Err(error) = write_message(&mut connection, &SendFilesReply { error }) {
                tracing::warn!(%error, "the answer to a send request was not delivered");
            }
        }
    });
    receiver
}

/// Hands the files to the running helper, and fails with its answer when
/// the transfer did not start.
fn request_send(helper_pid: u32, paths: &[PathBuf]) -> anyhow::Result<()> {
    let paths = paths
        .iter()
        .map(|path| {
            path.to_str()
                .map(str::to_string)
                .with_context(|| format!("{} has a name that is not valid Unicode", path.display()))
        })
        .collect::<anyhow::Result<Vec<String>>>()?;
    let mut pipe = pipe::connect_request(&send_pipe_name(helper_pid), helper_pid)
        .context("DesktopArc's helper does not run, so no client may receive files")?;
    write_message(&mut pipe, &SendFilesRequest { paths })?;
    let reply = read_message::<_, SendFilesReply>(&mut pipe)?.context("the DesktopArc helper did not answer")?;
    if !reply.error.is_empty() {
        anyhow::bail!(reply.error);
    }
    Ok(())
}

fn send_pipe_name(helper_pid: u32) -> String {
    pipe::pipe_name(&helper_pid.to_string(), "user-send")
}

/// Access for SYSTEM and the account this process runs as.
fn own_account_only() -> anyhow::Result<SecurityDescriptor> {
    let mut token = HANDLE::default();
    unsafe { OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut token)? };
    let token = unsafe { OwnedHandle::from_raw_handle(token.0) };
    let sid = token_user_sid(HANDLE(token.as_raw_handle()))?;
    Ok(SecurityDescriptor::system_and_account(&sid)?)
}

struct Helper {
    /// Where received files go.
    folder: PathBuf,
    /// Where files the client copied arrive when an app pastes them.
    clipboard_folder: PathBuf,
    transfers: FileTransfers,
    events: File,
    send_to: SendTo,
    /// The open dialog of an attended request.
    approval: Option<ApprovalDialog>,
    approval_replies: Sender<ApprovalReply>,
    paste: paste::Paste,
    /// Numbers the requests for files the client copied.
    next_request: u64,
    /// Pastes that wait for a requested file, by request.
    entry_replies: HashMap<u64, Sender<Result<(), String>>>,
    /// The request each running requested transfer answers.
    requested_transfers: HashMap<TransferId, u64>,
}

impl Helper {
    /// Returns false when the helper shuts down.
    fn handle(&mut self, command: Command) -> anyhow::Result<bool> {
        match command {
            Command::FilePolicy(policy) => {
                if !policy.may_send {
                    self.transfers.stop_sharing();
                }
                if !policy.allowed {
                    self.paste.clear();
                }
                self.send_to.show(policy.may_send.then_some(policy.client_name.as_str()));
                self.transfers.set_policy(receive_policy(policy, &self.folder));
            }
            Command::ShareFiles(files) => self.share_files(files)?,
            Command::PlaceClientFiles(data) => match FileList::decode(data.as_slice()) {
                Ok(list) => {
                    delete_clipboard_files(&self.clipboard_folder);
                    let folder = self.clipboard_folder.join(list.list.to_string());
                    self.paste.place(list, folder);
                }
                Err(error) => tracing::warn!(%error, "the client's file list does not decode"),
            },
            Command::AskApproval(prompt) => {
                tracing::info!(request = prompt.request, control = prompt.control, "attended request shown");
                if let Some(previous) = self.approval.take() {
                    previous.close();
                }
                self.approval = Some(approval::show(prompt, self.approval_replies.clone())?);
            }
            Command::CloseApproval(request) => {
                if let Some(dialog) = self.approval.take_if(|dialog| dialog.request == request) {
                    dialog.close();
                }
            }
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
                self.send_to.show(None);
                self.paste.clear();
            }
            Command::Shutdown(_) => return Ok(false),
        }
        Ok(true)
    }

    /// Starts sending files from the Send to menu. Returns why the transfer
    /// did not start, or an empty text when it started.
    fn send_files(&mut self, paths: &[PathBuf]) -> anyhow::Result<String> {
        if self.send_to.client().is_none() {
            return Ok("No connected client may receive files from this computer.".into());
        }
        match self.transfers.send(paths) {
            Ok(events) => {
                self.forward(events)?;
                Ok(String::new())
            }
            Err(error) => Ok(error.to_string()),
        }
    }

    /// The person at the console chose in the dialog of the open request.
    fn approval_replied(&mut self, reply: ApprovalReply) -> anyhow::Result<()> {
        if self.approval.take_if(|dialog| dialog.request == reply.request).is_none() {
            return Ok(());
        }
        tracing::info!(request = reply.request, choice = ?reply.choice(), "attended request answered");
        self.send(Event::ApprovalReply(reply))
    }

    /// Lists the files the host user copied for the agent's clipboard offer.
    /// The client's requests for them are served from the list until the
    /// next copy replaces it. Files that cannot be listed are not offered.
    fn share_files(&mut self, files: ClipboardFiles) -> anyhow::Result<()> {
        let paths: Vec<PathBuf> = files.paths.iter().map(PathBuf::from).collect();
        let shared = match self.transfers.share(&paths) {
            Ok(shared) => shared,
            Err(error) => {
                tracing::warn!(%error, "the copied files cannot be shared");
                return Ok(());
            }
        };
        tracing::info!(
            entries = shared.list.entries.len(),
            skipped_links = shared.skipped.len(),
            "copied files shared with the client"
        );
        let names: Vec<String> =
            paths.iter().filter_map(|path| path.file_name()).map(|name| name.to_string_lossy().into_owned()).collect();
        self.send(Event::SharedFiles(ClipboardFileList {
            copy: files.copy,
            list: shared.list.encode_to_vec(),
            names: names.join("\n"),
        }))
    }

    /// An app pastes a file the client copied. The client sends it as a
    /// requested transfer, which answers the paste when it ends.
    fn request_entry(&mut self, request: paste::EntryRequest) -> anyhow::Result<()> {
        self.next_request += 1;
        self.entry_replies.insert(self.next_request, request.reply);
        let events = self.transfers.request(self.next_request, request.list, vec![request.entry], request.folder);
        self.forward(events)
    }

    /// A requested transfer ended, which answers the paste that waits for it.
    fn requested_transfer_ended(&mut self, id: TransferId, result: Result<(), String>) {
        if let Some(request) = self.requested_transfers.remove(&id) {
            self.answer_request(request, result);
        }
    }

    fn answer_request(&mut self, request: u64, result: Result<(), String>) {
        if let Some(reply) = self.entry_replies.remove(&request) {
            let _ = reply.send(result);
        }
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
                    self.answer_request(request, Err(message));
                    continue;
                }
                TransferEvent::Started { id, names, total_bytes, skipped, request } => {
                    tracing::info!(
                        ?id,
                        items = names.len(),
                        total_bytes,
                        skipped_links = skipped.len(),
                        "transfer started"
                    );
                    if let Some(request) = request {
                        self.requested_transfers.insert(id, request);
                    }
                    report(id, FileTransferStage::Started, names.len() as u32, total_bytes, String::new())
                }
                TransferEvent::Finished { id, .. } => {
                    tracing::info!(?id, "transfer finished");
                    self.requested_transfer_ended(id, Ok(()));
                    report(id, FileTransferStage::Finished, 0, 0, String::new())
                }
                TransferEvent::Cancelled { id } => {
                    tracing::info!(?id, "transfer cancelled");
                    self.requested_transfer_ended(id, Err("the transfer was cancelled".into()));
                    report(id, FileTransferStage::Cancelled, 0, 0, String::new())
                }
                TransferEvent::Failed { id, message } => {
                    tracing::warn!(?id, %message, "transfer failed");
                    self.requested_transfer_ended(id, Err(message.clone()));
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

/// Deletes the files of earlier client copies, which no paste needs anymore.
fn delete_clipboard_files(folder: &Path) {
    if let Err(error) = std::fs::remove_dir_all(folder)
        && error.kind() != std::io::ErrorKind::NotFound
    {
        tracing::warn!(%error, "files of an earlier client copy are not deleted");
    }
}

pub(crate) fn known_folder(id: &GUID) -> anyhow::Result<PathBuf> {
    let path = unsafe { SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, None)? };
    let text = unsafe { path.to_string() };
    unsafe { CoTaskMemFree(Some(path.0.cast_const().cast())) };
    Ok(PathBuf::from(text?))
}

/// Logs a panic in any thread, which the service's missing console would lose.
fn log_panics() {
    let default_hook = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |info| {
        tracing::error!(thread = std::thread::current().name().unwrap_or("unnamed"), "{info}");
        default_hook(info);
    }));
}
