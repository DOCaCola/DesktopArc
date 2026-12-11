// SPDX-License-Identifier: MPL-2.0

//! Both sides' view of the transfers of a session.

use std::collections::VecDeque;
use std::path::PathBuf;

use arc_proto::Message;
use arc_proto::v1::file_message::Body;
use arc_proto::v1::{FileAccept, FileAck, FileCancel, FileComplete, FileMessage, FileOffer, FileRefusal, FileRefuse};

use crate::ACK_INTERVAL;
use crate::incoming::{Incoming, ReceiveError};
use crate::outgoing::{Outgoing, SendError};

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
    Started {
        id: TransferId,
        names: Vec<String>,
        total_bytes: u64,
        skipped: Vec<String>,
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
}

/// The transfers of one session. Sent transfers wait in line, and one
/// received transfer runs at a time, since the peer sends one at a time too.
pub struct FileTransfers {
    policy: ReceivePolicy,
    next_number: u64,
    /// The running transfer first, then those that wait for it.
    outgoing: VecDeque<Outgoing>,
    incoming: Option<Incoming>,
}

impl FileTransfers {
    pub fn new(policy: ReceivePolicy) -> FileTransfers {
        FileTransfers { policy, next_number: 1, outgoing: VecDeque::new(), incoming: None }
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
        }];
        self.outgoing.push_back(outgoing);
        if self.outgoing.len() == 1 {
            events.extend(self.offer_next());
        }
        Ok(events)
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
    /// and tells the peer about the running ones.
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

    /// Reports every transfer as failed and deletes the file that was still arriving.
    fn fail_all(&mut self, message: &str) -> Vec<TransferEvent> {
        let message = message.to_string();
        let mut events: Vec<TransferEvent> = self
            .outgoing
            .drain(..)
            .map(|outgoing| TransferEvent::Failed { id: sending(outgoing.number), message: message.clone() })
            .collect();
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
        })
    }

    /// Accepts an offer under the policy, or refuses it with the reason.
    fn offered(&mut self, offer: FileOffer) -> Vec<TransferEvent> {
        let refuse = |reason: FileRefusal, message: String| {
            vec![send(Body::Refuse(FileRefuse { transfer: offer.transfer, reason: reason as i32, message }))]
        };
        let (folder, max_bytes) = match &self.policy {
            ReceivePolicy::Refused { reason, message } => return refuse(*reason, message.clone()),
            ReceivePolicy::Allowed { folder, max_bytes } => (folder.clone(), *max_bytes),
        };
        if self.incoming.is_some() {
            return refuse(FileRefusal::Unspecified, "another transfer is still arriving".into());
        }
        if max_bytes > 0 && offer.total_size > max_bytes {
            return refuse(FileRefusal::TooLarge, format!("transfers can be at most {max_bytes} bytes"));
        }
        match Incoming::accept(&offer, &folder) {
            Ok(incoming) => {
                let id = receiving(offer.transfer);
                let started = TransferEvent::Started {
                    id,
                    names: incoming.top_names(),
                    total_bytes: incoming.total(),
                    skipped: Vec::new(),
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
            Err(ReceiveError::Path(error)) => refuse(FileRefusal::BadPath, error.to_string()),
            Err(error) => refuse(FileRefusal::Unspecified, error.to_string()),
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

fn send(body: Body) -> TransferEvent {
    TransferEvent::Send(FileMessage { body: Some(body) })
}

fn cancel_message(transfer: u64, by_receiver: bool, message: &str) -> TransferEvent {
    send(Body::Cancel(FileCancel { transfer, by_receiver, message: message.to_string() }))
}
