// SPDX-License-Identifier: MPL-2.0

//! Both sides' view of the transfers of a session.

use std::collections::{HashMap, VecDeque};
use std::path::PathBuf;

use arc_proto::Message;
use arc_proto::v1::file_message::Body;
use arc_proto::v1::{
    FileAccept, FileAck, FileCancel, FileComplete, FileList, FileMessage, FileOffer, FileRefusal, FileRefuse,
    FileRequest, FileUnavailable,
};

use crate::ACK_INTERVAL;
use crate::incoming::{Incoming, ReceiveError};
use crate::outgoing::{Outgoing, SendError, SharedList};

/// Whether this side sends or receives a transfer.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum Direction {
    Sending,
    Receiving,
}

/// Names a transfer on this side. Each side numbers the transfers it sends.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct TransferId {
    pub direction: Direction,
    pub number: u64,
}

/// Whether this side takes the files the peer offers, and where they go.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ReceivePolicy {
    Allowed {
        folder: PathBuf,
        /// The largest transfer in bytes, 0 for no limit.
        max_bytes: u64,
    },
    Refused {
        reason: FileRefusal,
        message: String,
    },
}

/// What the side running the transfers does next.
#[derive(Clone, Debug, PartialEq)]
pub enum TransferEvent {
    /// A message for the peer on the files channel.
    Send(FileMessage),
    /// A transfer started, with the names of the items the sender chose.
    /// A sending side lists the symbolic links inside folders that stay behind.
    /// A transfer of files on the clipboard names the receiving side's request.
    Started {
        id: TransferId,
        names: Vec<String>,
        total_bytes: u64,
        skipped: Vec<String>,
        request: Option<u64>,
    },
    /// The receiver wrote this many bytes so far.
    Progress {
        id: TransferId,
        bytes: u64,
        total_bytes: u64,
    },
    /// Every file arrived. A receiving side gets the paths of the items the sender chose.
    Finished {
        id: TransferId,
        paths: Vec<PathBuf>,
    },
    /// This side's user cancelled the transfer.
    Cancelled {
        id: TransferId,
    },
    Failed {
        id: TransferId,
        message: String,
    },
    /// A request of this side for files on the peer's clipboard brings no
    /// transfer, because the peer cannot answer it or the connection was lost.
    Unavailable {
        request: u64,
        message: String,
    },
}

/// Files this side put on the clipboard, design document 16.
#[derive(Clone, Debug, PartialEq)]
pub struct SharedFiles {
    /// Travels encoded as the clipboard format `application/x-desktoparc-file-list`.
    pub list: FileList,
    /// The symbolic links inside folders that stay behind, as paths of the list.
    pub skipped: Vec<String>,
}

/// The transfers of one session. Sent transfers wait in line, and one
/// received transfer runs at a time, since the peer sends one at a time too.
/// It also keeps the files this side shares on the clipboard, and the
/// requests this side made for files on the peer's clipboard.
pub struct FileTransfers {
    policy: ReceivePolicy,
    next_number: u64,
    /// The running transfer first, then those that wait for it.
    outgoing: VecDeque<Outgoing>,
    incoming: Option<Incoming>,
    next_list: u64,
    shared: Option<SharedList>,
    /// The folder each of this side's requests receives into, until its transfer arrives.
    requests: HashMap<u64, PathBuf>,
}

impl FileTransfers {
    pub fn new(policy: ReceivePolicy) -> FileTransfers {
        FileTransfers {
            policy,
            next_number: 1,
            outgoing: VecDeque::new(),
            incoming: None,
            next_list: 1,
            shared: None,
            requests: HashMap::new(),
        }
    }

    /// Applies to offers that arrive from now on.
    pub fn set_policy(&mut self, policy: ReceivePolicy) {
        self.policy = policy;
    }

    /// Lines up the files and folders at these paths for the peer.
    pub fn send(&mut self, paths: &[PathBuf]) -> Result<Vec<TransferEvent>, SendError> {
        let outgoing = Outgoing::new(self.next_number, paths)?;
        self.next_number += 1;
        let id = sending(outgoing.number);
        let mut events = vec![TransferEvent::Started {
            id,
            names: outgoing.top_names(),
            total_bytes: outgoing.total(),
            skipped: outgoing.skipped.clone(),
            request: None,
        }];
        events.extend(self.line_up(outgoing));
        Ok(events)
    }

    /// Lists the files and folders at these paths as this side's files on
    /// the clipboard, replacing the previous list. Their data travels when
    /// the peer requests entries.
    pub fn share(&mut self, paths: &[PathBuf]) -> Result<SharedFiles, SendError> {
        let shared = SharedList::new(self.next_list, paths)?;
        self.next_list += 1;
        let files = SharedFiles { list: shared.file_list(), skipped: shared.skipped.clone() };
        self.shared = Some(shared);
        Ok(files)
    }

    /// Asks the peer for entries of a list it shared, which arrive in the
    /// folder as a transfer that names the request. The caller numbers its
    /// requests. The folder keeps the entries' paths, and their files replace
    /// files of the same name there.
    pub fn request(&mut self, request: u64, list: u64, entries: Vec<u32>, folder: PathBuf) -> Vec<TransferEvent> {
        self.requests.insert(request, folder);
        vec![send(Body::Request(FileRequest { request, list, entries }))]
    }

    /// Stops serving the shared list, as when the peer may no longer
    /// receive files. Requests for it get an unavailable answer.
    pub fn stop_sharing(&mut self) {
        self.shared = None;
    }

    /// Cancels a transfer of either direction. The peer learns of it, and
    /// the receiving side deletes the file that was still arriving.
    pub fn cancel(&mut self, id: TransferId) -> Vec<TransferEvent> {
        match id.direction {
            Direction::Sending => {
                let Some(position) = self.outgoing.iter().position(|outgoing| outgoing.number == id.number) else {
                    return Vec::new();
                };
                self.outgoing.remove(position);
                let mut events = vec![TransferEvent::Cancelled { id }];
                if position == 0 {
                    events.push(cancel_message(id.number, false, "the sender cancelled the transfer"));
                    events.extend(self.offer_next());
                }
                events
            }
            Direction::Receiving => match self.incoming.take_if(|incoming| incoming.number == id.number) {
                Some(mut incoming) => {
                    incoming.discard();
                    vec![
                        cancel_message(id.number, true, "the receiver cancelled the transfer"),
                        TransferEvent::Cancelled { id },
                    ]
                }
                None => Vec::new(),
            },
        }
    }

    /// Fails every transfer, because the files channel went away with the connection.
    pub fn connection_lost(&mut self) -> Vec<TransferEvent> {
        self.fail_all("the connection was lost")
    }

    /// Ends every transfer, as when this side may no longer transfer files,
    /// and tells the peer about the running ones. The files this side shares stay.
    pub fn cancel_all(&mut self, message: &str) -> Vec<TransferEvent> {
        let mut events = Vec::new();
        if let Some(outgoing) = self.outgoing.front() {
            events.push(cancel_message(outgoing.number, false, message));
        }
        if let Some(incoming) = &self.incoming {
            events.push(cancel_message(incoming.number, true, message));
        }
        events.extend(self.fail_all(message));
        events
    }

    /// Reports every transfer and open request as failed and deletes the file that was still arriving.
    fn fail_all(&mut self, message: &str) -> Vec<TransferEvent> {
        let message = message.to_string();
        let mut events: Vec<TransferEvent> = self
            .outgoing
            .drain(..)
            .map(|outgoing| TransferEvent::Failed { id: sending(outgoing.number), message: message.clone() })
            .collect();
        events.extend(
            self.requests.drain().map(|(request, _)| TransferEvent::Unavailable { request, message: message.clone() }),
        );
        if let Some(mut incoming) = self.incoming.take() {
            incoming.discard();
            events.push(TransferEvent::Failed { id: receiving(incoming.number), message });
        }
        events
    }

    /// Handles a message from the peer's files channel.
    pub fn peer_message(&mut self, data: &[u8]) -> Result<Vec<TransferEvent>, arc_proto::DecodeError> {
        let Some(body) = FileMessage::decode(data)?.body else {
            return Ok(Vec::new());
        };
        Ok(match body {
            Body::Offer(offer) => self.offered(offer),
            Body::Accept(accept) => match self.running_outgoing(accept.transfer) {
                Some(outgoing) => {
                    outgoing.accept();
                    self.fill()
                }
                None => Vec::new(),
            },
            Body::Refuse(refuse) => match self.running_outgoing(refuse.transfer) {
                Some(_) => self.end_outgoing(TransferEvent::Failed {
                    id: sending(refuse.transfer),
                    message: format!("the other side refused the files: {}", refuse.message),
                }),
                None => Vec::new(),
            },
            Body::Ack(ack) => match self.running_outgoing(ack.transfer) {
                Some(outgoing) => {
                    outgoing.acknowledged = ack.bytes;
                    let progress = TransferEvent::Progress {
                        id: sending(ack.transfer),
                        bytes: ack.bytes,
                        total_bytes: outgoing.total(),
                    };
                    let mut events = vec![progress];
                    events.extend(self.fill());
                    events
                }
                None => Vec::new(),
            },
            Body::Complete(complete) => match self.running_outgoing(complete.transfer) {
                Some(_) => {
                    self.end_outgoing(TransferEvent::Finished { id: sending(complete.transfer), paths: Vec::new() })
                }
                None => Vec::new(),
            },
            Body::Cancel(cancel) if cancel.by_receiver => match self.running_outgoing(cancel.transfer) {
                Some(_) => {
                    self.end_outgoing(TransferEvent::Failed { id: sending(cancel.transfer), message: cancel.message })
                }
                None => Vec::new(),
            },
            Body::Cancel(cancel) => match self.incoming.take_if(|incoming| incoming.number == cancel.transfer) {
                Some(mut incoming) => {
                    incoming.discard();
                    vec![TransferEvent::Failed { id: receiving(cancel.transfer), message: cancel.message }]
                }
                None => Vec::new(),
            },
            Body::Chunk(chunk) => {
                let number = chunk.transfer;
                self.receive(number, |incoming| incoming.chunk(&chunk))
            }
            Body::EntryDone(done) => {
                let number = done.transfer;
                self.receive(number, |incoming| incoming.entry_done(&done))
            }
            Body::Request(request) => self.requested(request),
            Body::Unavailable(unavailable) => match self.requests.remove(&unavailable.request) {
                Some(_) => {
                    vec![TransferEvent::Unavailable { request: unavailable.request, message: unavailable.message }]
                }
                None => Vec::new(),
            },
        })
    }

    /// Lines up the entries the peer requested of this side's list, or tells it why not.
    fn requested(&mut self, request: FileRequest) -> Vec<TransferEvent> {
        let outgoing = match &self.shared {
            Some(shared) if shared.number == request.list => {
                shared.requested(self.next_number, request.request, &request.entries)
            }
            _ => {
                let message = "the files are no longer on the clipboard".to_string();
                return vec![send(Body::Unavailable(FileUnavailable { request: request.request, message }))];
            }
        };
        let Some(outgoing) = outgoing else {
            let message = "the request names no entry of the list".to_string();
            return vec![send(Body::Unavailable(FileUnavailable { request: request.request, message }))];
        };
        self.next_number += 1;
        let mut events = vec![TransferEvent::Started {
            id: sending(outgoing.number),
            names: outgoing.top_names(),
            total_bytes: outgoing.total(),
            skipped: Vec::new(),
            request: Some(request.request),
        }];
        events.extend(self.line_up(outgoing));
        events
    }

    /// Queues a transfer and offers it when no other one runs.
    fn line_up(&mut self, outgoing: Outgoing) -> Vec<TransferEvent> {
        self.outgoing.push_back(outgoing);
        match self.outgoing.len() {
            1 => self.offer_next(),
            _ => Vec::new(),
        }
    }

    /// Accepts an offer under the policy, or refuses it with the reason. An
    /// offer that answers this side's request goes to the request's folder.
    fn offered(&mut self, offer: FileOffer) -> Vec<TransferEvent> {
        let request = Some(offer.request).filter(|&request| request != 0);
        let folder = match request {
            None => self.policy_folder(offer.total_size),
            Some(request) => self
                .requests
                .remove(&request)
                .ok_or_else(|| (FileRefusal::Unspecified, "this side made no such request".to_string())),
        };
        let requested = request.filter(|_| folder.is_ok());
        let accepted = folder.and_then(|folder| match self.incoming {
            Some(_) => Err((FileRefusal::Unspecified, "another transfer is still arriving".to_string())),
            None => Incoming::accept(&offer, &folder).map_err(refusal),
        });
        let incoming = match accepted {
            Ok(incoming) => incoming,
            Err((reason, message)) => {
                let refuse = FileRefuse { transfer: offer.transfer, reason: reason as i32, message: message.clone() };
                let mut events = vec![send(Body::Refuse(refuse))];
                events.extend(requested.map(|request| TransferEvent::Unavailable { request, message }));
                return events;
            }
        };
        let started = TransferEvent::Started {
            id: receiving(offer.transfer),
            names: incoming.top_names(),
            total_bytes: incoming.total(),
            skipped: Vec::new(),
            request,
        };
        let mut events = vec![started, send(Body::Accept(FileAccept { transfer: offer.transfer }))];
        // A transfer of empty folders is complete at once.
        if incoming.is_complete() {
            events.extend(self.complete(incoming));
        } else {
            self.incoming = Some(incoming);
        }
        events
    }

    /// The folder for an offer this side did not request, or why the policy refuses it.
    fn policy_folder(&self, total_size: u64) -> Result<PathBuf, (FileRefusal, String)> {
        match &self.policy {
            ReceivePolicy::Refused { reason, message } => Err((*reason, message.clone())),
            ReceivePolicy::Allowed { max_bytes, .. } if *max_bytes > 0 && total_size > *max_bytes => {
                Err((FileRefusal::TooLarge, format!("transfers can be at most {max_bytes} bytes")))
            }
            ReceivePolicy::Allowed { folder, .. } => Ok(folder.clone()),
        }
    }

    /// Writes what arrived, acknowledges each `ACK_INTERVAL`, and completes
    /// the transfer after its last file. A failure cancels the transfer.
    fn receive(
        &mut self,
        number: u64,
        write: impl FnOnce(&mut Incoming) -> Result<(), ReceiveError>,
    ) -> Vec<TransferEvent> {
        let Some(mut incoming) = self.incoming.take_if(|incoming| incoming.number == number) else {
            return Vec::new();
        };
        let id = receiving(number);
        let before = incoming.written;
        if let Err(error) = write(&mut incoming) {
            incoming.discard();
            let message = error.to_string();
            return vec![cancel_message(number, true, &message), TransferEvent::Failed { id, message }];
        }
        if incoming.is_complete() {
            return self.complete(incoming);
        }
        let mut events = Vec::new();
        if incoming.written / ACK_INTERVAL > before / ACK_INTERVAL {
            events.push(send(Body::Ack(FileAck { transfer: number, bytes: incoming.written })));
            events.push(TransferEvent::Progress { id, bytes: incoming.written, total_bytes: incoming.total() });
        }
        self.incoming = Some(incoming);
        events
    }

    fn complete(&mut self, incoming: Incoming) -> Vec<TransferEvent> {
        let number = incoming.number;
        vec![
            send(Body::Ack(FileAck { transfer: number, bytes: incoming.written })),
            send(Body::Complete(FileComplete { transfer: number })),
            TransferEvent::Finished { id: receiving(number), paths: incoming.top_paths().to_vec() },
        ]
    }

    /// The transfer that runs, when it has this number.
    fn running_outgoing(&mut self, number: u64) -> Option<&mut Outgoing> {
        self.outgoing.front_mut().filter(|outgoing| outgoing.number == number)
    }

    /// Ends the running transfer with this event and offers the next one.
    fn end_outgoing(&mut self, event: TransferEvent) -> Vec<TransferEvent> {
        self.outgoing.pop_front();
        let mut events = vec![event];
        events.extend(self.offer_next());
        events
    }

    fn offer_next(&mut self) -> Vec<TransferEvent> {
        match self.outgoing.front() {
            Some(outgoing) => vec![send(Body::Offer(outgoing.offer()))],
            None => Vec::new(),
        }
    }

    /// Sends what the window allows of the running transfer. A file that
    /// cannot be read ends the transfer.
    fn fill(&mut self) -> Vec<TransferEvent> {
        let outgoing = self.outgoing.front_mut().expect("called for the running transfer");
        let number = outgoing.number;
        match outgoing.fill() {
            Ok(bodies) => bodies.into_iter().map(send).collect(),
            Err(error) => {
                let message = error.to_string();
                let mut events = vec![cancel_message(number, false, &message)];
                events.extend(self.end_outgoing(TransferEvent::Failed { id: sending(number), message }));
                events
            }
        }
    }
}

fn sending(number: u64) -> TransferId {
    TransferId { direction: Direction::Sending, number }
}

fn receiving(number: u64) -> TransferId {
    TransferId { direction: Direction::Receiving, number }
}

/// The refusal of an offer that cannot be received.
fn refusal(error: ReceiveError) -> (FileRefusal, String) {
    let reason = match error {
        ReceiveError::Path(_) => FileRefusal::BadPath,
        _ => FileRefusal::Unspecified,
    };
    (reason, error.to_string())
}

fn send(body: Body) -> TransferEvent {
    TransferEvent::Send(FileMessage { body: Some(body) })
}

fn cancel_message(transfer: u64, by_receiver: bool, message: &str) -> TransferEvent {
    send(Body::Cancel(FileCancel { transfer, by_receiver, message: message.to_string() }))
}
