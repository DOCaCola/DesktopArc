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

use std::path::PathBuf;
use std::sync::Arc;
use std::thread::JoinHandle;

use arc_files::{Direction, FileTransfers, ReceivePolicy, TransferEvent, TransferId};
use arc_proto::Message;
use arc_proto::v1::FileRefusal;
use crossbeam_channel::{Receiver, Sender};

use crate::SessionDelegate;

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
    /// stay behind, and their names as the host would have seen them.
    Started { names: Vec<String>, total_bytes: u64, skipped: Vec<String> },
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

pub(crate) enum FilesRequest {
    Send(Vec<PathBuf>),
    Cancel(FileTransferId),
    Options(FileOptions),
}

/// A message for the files channel, from the connection with this number.
pub(crate) struct OutgoingMessage {
    pub connection: u64,
    pub data: Vec<u8>,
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
    pub(crate) outgoing: Receiver<OutgoingMessage>,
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
    outgoing: Sender<OutgoingMessage>,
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

    fn apply_policy(&mut self) {
        self.transfers.set_policy(receive_policy(&self.options, self.permitted));
    }

    fn report(&self, events: Vec<TransferEvent>) {
        for event in events {
            let (id, update) = match event {
                TransferEvent::Send(message) => {
                    let message = OutgoingMessage { connection: self.connection, data: message.encode_to_vec() };
                    // The session thread drops the receiver only after the End command.
                    self.outgoing.send(message).expect("the session thread receives until it ends the transfers");
                    continue;
                }
                TransferEvent::Started { id, names, total_bytes, skipped } => {
                    (id, FileTransferUpdate::Started { names, total_bytes, skipped })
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
