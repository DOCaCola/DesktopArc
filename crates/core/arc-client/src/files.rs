// SPDX-License-Identifier: MPL-2.0

//! File transfer in the client, design document 16.
//!
//! The transfers run on their own thread, since reading, hashing, and
//! writing files would hold up video and input on the session thread. The
//! session thread passes it the files channel's messages and the user's
//! requests, and sends the messages it produces. Each message carries the
//! number of the connection it belongs to, so the session drops what a
//! lost connection left behind instead of sending it on the next one.
//!
//! Files cross only while this client owns input and the computer's
//! settings allow the direction. Losing input cancels every transfer.
//!
//! Files on the clipboard use the same thread. It lists the files the
//! client copied before the clipboard offer goes out, and fetches entries
//! of the host's list into a folder the client picks when a paste needs them.

use std::path::PathBuf;
use std::sync::Arc;
use std::thread::JoinHandle;

use arc_clipboard::MIME_FILE_LIST;
use arc_files::{Direction, FileTransfers, ReceivePolicy, SharedFiles, TransferEvent, TransferId};
use arc_proto::Message;
use arc_proto::v1::{FileList, FileRefusal};
use crossbeam_channel::{Receiver, Sender};

use crate::SessionDelegate;
use crate::clipboard::{ClipboardData, ClipboardRequest};

/// Which files cross between this client and the host, and where the
/// host's files land. The host owner's settings can restrict it further.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct FileOptions {
    pub send_to_host: bool,
    pub receive_from_host: bool,
    /// The folder that receives the host's files. It is created when it is missing.
    pub receive_folder: String,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, uniffi::Enum)]
pub enum TransferDirection {
    ToHost,
    FromHost,
}

/// Names a transfer within its session. Each direction counts on its own.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, uniffi::Record)]
pub struct FileTransferId {
    pub direction: TransferDirection,
    pub number: u64,
}

#[derive(Clone, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum FileTransferUpdate {
    /// The transfer was lined up or accepted. The names are the files and
    /// folders the sender chose, for files from the host as they landed. A
    /// transfer to the host lists the symbolic links inside folders that
    /// stay behind, and their names as the host would have seen them. A
    /// transfer of files on the clipboard names the request it answers,
    /// the host's for files to the host and the client's for files from it.
    Started { names: Vec<String>, total_bytes: u64, skipped: Vec<String>, request: Option<u64> },
    /// The receiver wrote this many bytes so far.
    Progress { bytes: u64, total_bytes: u64 },
    /// Every file arrived. For files from the host, the paths of the chosen items.
    Finished { paths: Vec<String> },
    /// The user cancelled the transfer on this client.
    Cancelled,
    /// The host refused or cancelled the transfer, the connection was lost,
    /// or a file could not be read or written.
    Failed { message: String },
}

/// Files on the host's clipboard, design document 16.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct HostFileList {
    pub list: u64,
    /// The names of the files and folders the host's user copied, in order.
    pub names: Vec<String>,
    /// The entries with the folders' contents, which
    /// `ClientSession::request_host_files` names by their index from 0.
    pub entry_count: u32,
    pub total_bytes: u64,
}

impl HostFileList {
    pub(crate) fn decode(data: &[u8]) -> Result<HostFileList, arc_proto::DecodeError> {
        let list = FileList::decode(data)?;
        let mut names: Vec<String> = Vec::new();
        for entry in &list.entries {
            let name = entry.path.split('/').next().expect("split yields a first part");
            if names.last().is_none_or(|last| last != name) {
                names.push(name.to_string());
            }
        }
        Ok(HostFileList {
            list: list.list,
            names,
            entry_count: list.entries.len() as u32,
            total_bytes: list.total_size,
        })
    }
}

pub(crate) enum FilesRequest {
    Send(Vec<PathBuf>),
    Cancel(FileTransferId),
    Options(FileOptions),
    /// Lists the files of a clipboard request and hands the request back with the list as a format.
    ListClipboard {
        change: u64,
        request: ClipboardRequest,
        files: Vec<PathBuf>,
    },
    /// Asks the host for entries of its list, which arrive in the folder.
    Fetch {
        request: u64,
        list: u64,
        entries: Vec<u32>,
        folder: PathBuf,
    },
}

/// What the transfer thread hands the session thread.
pub(crate) enum FilesOutput {
    /// A message for the files channel, from the connection with this number.
    Message { connection: u64, data: Vec<u8> },
    /// A clipboard request whose files were listed, with the number of the
    /// client's clipboard change it belongs to.
    Listed { change: u64, request: ClipboardRequest },
}

enum Command {
    Request(FilesRequest),
    HostMessage(Vec<u8>),
    /// Whether this client owns input.
    Permitted(bool),
    /// The connection with the current number broke, and the next one gets the next number.
    ConnectionLost,
    End,
}

/// The session thread's handle to the transfer thread.
pub(crate) struct Files {
    commands: Sender<Command>,
    pub(crate) outgoing: Receiver<FilesOutput>,
    thread: Option<JoinHandle<()>>,
}

impl Files {
    pub(crate) fn start(id: u64, options: FileOptions, delegate: Arc<dyn SessionDelegate>) -> Files {
        let (commands, command_receiver) = crossbeam_channel::unbounded();
        let (outgoing_sender, outgoing) = crossbeam_channel::unbounded();
        let mut transfer_thread = TransferThread {
            transfers: FileTransfers::new(receive_policy(&options, false)),
            options,
            permitted: false,
            connection: 0,
            delegate,
            outgoing: outgoing_sender,
        };
        let thread = std::thread::Builder::new()
            .name(format!("arc-client-{id}-files"))
            .spawn(move || transfer_thread.run(command_receiver))
            .expect("the file transfer thread starts");
        Files { commands, outgoing, thread: Some(thread) }
    }

    pub(crate) fn request(&self, request: FilesRequest) {
        self.command(Command::Request(request));
    }

    pub(crate) fn host_message(&self, data: &[u8]) {
        self.command(Command::HostMessage(data.to_vec()));
    }

    pub(crate) fn set_permitted(&self, owns_input: bool) {
        self.command(Command::Permitted(owns_input));
    }

    pub(crate) fn connection_lost(&self) {
        self.command(Command::ConnectionLost);
    }

    fn command(&self, command: Command) {
        self.commands.send(command).expect("the file transfer thread runs until the session drops it");
    }
}

/// Ends the transfers before the session reports that it closed, so the
/// client hears of every transfer first and no partial file stays behind.
impl Drop for Files {
    fn drop(&mut self) {
        self.command(Command::End);
        let thread = self.thread.take().expect("joined only here");
        if thread.join().is_err() {
            tracing::error!("the file transfer thread panicked");
        }
    }
}

const NOT_IN_CONTROL: &str = "files cross only while this client controls the host";

struct TransferThread {
    transfers: FileTransfers,
    options: FileOptions,
    permitted: bool,
    /// Counts the connections, so messages of a lost one never reach the next.
    connection: u64,
    delegate: Arc<dyn SessionDelegate>,
    outgoing: Sender<FilesOutput>,
}

impl TransferThread {
    fn run(&mut self, commands: Receiver<Command>) {
        for command in commands {
            let events = match command {
                Command::Request(FilesRequest::Send(paths)) => self.send(&paths),
                Command::Request(FilesRequest::Cancel(id)) => self.transfers.cancel(transfer_id(id)),
                Command::Request(FilesRequest::Options(options)) => {
                    self.options = options;
                    self.apply_policy();
                    Vec::new()
                }
                Command::Request(FilesRequest::ListClipboard { change, mut request, files }) => {
                    if let Some(shared) = self.share(&files) {
                        request.add_format(ClipboardData {
                            mime: MIME_FILE_LIST.into(),
                            data: shared.list.encode_to_vec(),
                        });
                    }
                    self.output(FilesOutput::Listed { change, request });
                    Vec::new()
                }
                Command::Request(FilesRequest::Fetch { request, list, entries, folder }) => {
                    self.fetch(request, list, entries, folder)
                }
                Command::HostMessage(data) => match self.transfers.peer_message(&data) {
                    Ok(events) => events,
                    Err(error) => {
                        tracing::warn!(%error, "a files message from the host does not decode");
                        Vec::new()
                    }
                },
                Command::Permitted(owns_input) => {
                    let lost = self.permitted && !owns_input;
                    self.permitted = owns_input;
                    self.apply_policy();
                    if lost { self.transfers.cancel_all("this client no longer controls the host") } else { Vec::new() }
                }
                Command::ConnectionLost => {
                    self.connection += 1;
                    self.permitted = false;
                    self.apply_policy();
                    self.transfers.connection_lost()
                }
                Command::End => {
                    let events = self.transfers.cancel_all("the session ended");
                    self.report(events);
                    return;
                }
            };
            self.report(events);
        }
    }

    fn send(&mut self, paths: &[PathBuf]) -> Vec<TransferEvent> {
        if !self.options.send_to_host {
            self.delegate.on_error("sending files to the host is off in this computer's settings".into());
            return Vec::new();
        }
        if !self.permitted {
            self.delegate.on_error(NOT_IN_CONTROL.into());
            return Vec::new();
        }
        self.transfers.send(paths).unwrap_or_else(|error| {
            self.delegate.on_error(format!("the files were not sent: {error}"));
            Vec::new()
        })
    }

    /// Lists the copied files as this client's files on the clipboard while
    /// the settings let files go to the host. Their names and other formats
    /// cross without the list otherwise.
    fn share(&mut self, files: &[PathBuf]) -> Option<SharedFiles> {
        if !self.options.send_to_host {
            tracing::info!("copied files stay on the client, since sending files to the host is off");
            return None;
        }
        match self.transfers.share(files) {
            Ok(shared) => {
                if !shared.skipped.is_empty() {
                    tracing::info!(links = ?shared.skipped, "symbolic links in copied folders stay behind");
                }
                Some(shared)
            }
            Err(error) => {
                self.delegate.on_error(format!("the copied files are not shared with the host: {error}"));
                None
            }
        }
    }

    /// Asks the host for entries of its list while this client may receive files.
    fn fetch(&mut self, request: u64, list: u64, entries: Vec<u32>, folder: PathBuf) -> Vec<TransferEvent> {
        match receive_policy(&self.options, self.permitted) {
            ReceivePolicy::Allowed { .. } => self.transfers.request(request, list, entries, folder),
            ReceivePolicy::Refused { message, .. } => vec![TransferEvent::Unavailable { request, message }],
        }
    }

    fn apply_policy(&mut self) {
        self.transfers.set_policy(receive_policy(&self.options, self.permitted));
    }

    fn output(&self, output: FilesOutput) {
        // The session thread drops the receiver only after the End command.
        self.outgoing.send(output).expect("the session thread receives until it ends the transfers");
    }

    fn report(&self, events: Vec<TransferEvent>) {
        for event in events {
            let (id, update) = match event {
                TransferEvent::Send(message) => {
                    self.output(FilesOutput::Message { connection: self.connection, data: message.encode_to_vec() });
                    continue;
                }
                TransferEvent::Unavailable { request, message } => {
                    self.delegate.on_host_files_unavailable(request, message);
                    continue;
                }
                TransferEvent::Started { id, names, total_bytes, skipped, request } => {
                    (id, FileTransferUpdate::Started { names, total_bytes, skipped, request })
                }
                TransferEvent::Progress { id, bytes, total_bytes } => {
                    (id, FileTransferUpdate::Progress { bytes, total_bytes })
                }
                TransferEvent::Finished { id, paths } => {
                    let paths = paths.into_iter().map(|path| path.to_string_lossy().into_owned()).collect();
                    (id, FileTransferUpdate::Finished { paths })
                }
                TransferEvent::Cancelled { id } => (id, FileTransferUpdate::Cancelled),
                TransferEvent::Failed { id, message } => (id, FileTransferUpdate::Failed { message }),
            };
            self.delegate.on_file_transfer(file_transfer_id(id), update);
        }
    }
}

/// Offers from the host land in the receive folder while this client owns
/// input and takes the host's files.
fn receive_policy(options: &FileOptions, owns_input: bool) -> ReceivePolicy {
    if !options.receive_from_host {
        let message = "receiving files from the host is off in the client's settings".to_string();
        ReceivePolicy::Refused { reason: FileRefusal::Off, message }
    } else if !owns_input {
        ReceivePolicy::Refused { reason: FileRefusal::NotPermitted, message: NOT_IN_CONTROL.to_string() }
    } else {
        ReceivePolicy::Allowed { folder: PathBuf::from(&options.receive_folder), max_bytes: 0 }
    }
}

fn transfer_id(id: FileTransferId) -> TransferId {
    let direction = match id.direction {
        TransferDirection::ToHost => Direction::Sending,
        TransferDirection::FromHost => Direction::Receiving,
    };
    TransferId { direction, number: id.number }
}

fn file_transfer_id(id: TransferId) -> FileTransferId {
    let direction = match id.direction {
        Direction::Sending => TransferDirection::ToHost,
        Direction::Receiving => TransferDirection::FromHost,
    };
    FileTransferId { direction, number: id.number }
}
