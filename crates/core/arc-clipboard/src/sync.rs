// SPDX-License-Identifier: MPL-2.0

use std::collections::HashMap;

use arc_proto::v1::{
    ClipboardCancel, ClipboardChunk, ClipboardFormat, ClipboardMessage, ClipboardOffer, ClipboardRequest,
    clipboard_message::Body,
};

use crate::CHUNK_SIZE;

/// Directions and limits for one session. The host owner's settings and the
/// client's settings are combined before they reach this type, and the
/// stricter one wins.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ClipboardSettings {
    /// This side sends its clipboard to the remote side.
    pub send: bool,
    /// This side accepts the remote side's clipboard.
    pub receive: bool,
    pub max_format_bytes: u64,
    /// Content that password managers mark as sensitive crosses at all.
    pub sync_sensitive: bool,
}

/// Clipboard content read on this side, with each format as a MIME type.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct LocalContent {
    pub formats: Vec<(String, Vec<u8>)>,
    pub sensitive: bool,
}

/// What the platform layer has to do after a call into [`ClipboardSync`].
#[derive(Clone, Debug, PartialEq)]
pub enum SyncAction {
    /// Send this message on the clipboard channel.
    Send(ClipboardMessage),
    /// Place these formats on the local clipboard as delayed formats.
    PlaceDelayed { sequence: u64, mimes: Vec<String>, sensitive: bool },
    /// A delayed format finished its transfer, so a waiting paste can complete.
    FormatReady { sequence: u64, mime: String, data: Vec<u8> },
    /// The transfer of a remote offer ended without data, for a newer offer or a cancel.
    TransferCancelled { sequence: u64 },
}

#[derive(Debug)]
struct IncomingFormat {
    expected: u64,
    data: Vec<u8>,
    complete: bool,
}

#[derive(Debug)]
struct IncomingTransfer {
    sequence: u64,
    formats: HashMap<String, IncomingFormat>,
}

/// Clipboard state of one side of a session.
///
/// Sequence numbers count each side's own offers. A request refers to the
/// receiver's offer, and chunks and cancels refer to the sender's offer.
#[derive(Debug)]
pub struct ClipboardSync {
    settings: ClipboardSettings,
    next_sequence: u64,
    outgoing: Option<(u64, LocalContent)>,
    incoming: Option<IncomingTransfer>,
}

impl ClipboardSync {
    pub fn new(settings: ClipboardSettings) -> ClipboardSync {
        ClipboardSync { settings, next_sequence: 1, outgoing: None, incoming: None }
    }

    pub fn set_settings(&mut self, settings: ClipboardSettings) {
        self.settings = settings;
    }

    /// The local clipboard changed. The platform layer skips changes it made
    /// itself when it placed remote formats, so they never echo back.
    pub fn local_changed(&mut self, content: LocalContent) -> Vec<SyncAction> {
        if !self.settings.send || (content.sensitive && !self.settings.sync_sensitive) {
            self.outgoing = None;
            return Vec::new();
        }
        let formats: Vec<(String, Vec<u8>)> = content
            .formats
            .into_iter()
            .filter(|(_, data)| data.len() as u64 <= self.settings.max_format_bytes)
            .collect();
        if formats.is_empty() {
            self.outgoing = None;
            return Vec::new();
        }
        let sequence = self.next_sequence;
        self.next_sequence += 1;
        let offer = ClipboardOffer {
            sequence,
            formats: formats
                .iter()
                .map(|(mime, data)| ClipboardFormat { mime: mime.clone(), size: data.len() as u64 })
                .collect(),
            sensitive: content.sensitive,
        };
        self.outgoing = Some((sequence, LocalContent { formats, sensitive: content.sensitive }));
        vec![send(Body::Offer(offer))]
    }

    /// Handles a message from the remote side.
    pub fn handle_remote(&mut self, message: ClipboardMessage) -> Vec<SyncAction> {
        match message.body {
            Some(Body::Offer(offer)) => self.remote_offer(offer),
            Some(Body::Request(request)) => self.remote_request(request),
            Some(Body::Chunk(chunk)) => self.remote_chunk(chunk),
            Some(Body::Cancel(cancel)) => self.remote_cancel(cancel),
            None => Vec::new(),
        }
    }

    fn remote_offer(&mut self, offer: ClipboardOffer) -> Vec<SyncAction> {
        let mut actions = self.cancel_incoming();
        if !self.settings.receive || (offer.sensitive && !self.settings.sync_sensitive) {
            return actions;
        }
        let formats: HashMap<String, IncomingFormat> = offer
            .formats
            .into_iter()
            .filter(|format| format.size <= self.settings.max_format_bytes)
            .map(|format| {
                let incoming = IncomingFormat {
                    expected: format.size,
                    data: Vec::with_capacity(format.size as usize),
                    complete: false,
                };
                (format.mime, incoming)
            })
            .collect();
        if formats.is_empty() {
            return actions;
        }
        let mimes: Vec<String> = formats.keys().cloned().collect();
        actions.push(SyncAction::PlaceDelayed {
            sequence: offer.sequence,
            mimes: mimes.clone(),
            sensitive: offer.sensitive,
        });
        actions.push(send(Body::Request(ClipboardRequest { sequence: offer.sequence, mimes })));
        self.incoming = Some(IncomingTransfer { sequence: offer.sequence, formats });
        actions
    }

    fn remote_request(&mut self, request: ClipboardRequest) -> Vec<SyncAction> {
        let Some((sequence, content)) = &self.outgoing else {
            return vec![send(Body::Cancel(ClipboardCancel { sequence: request.sequence }))];
        };
        if *sequence != request.sequence {
            return vec![send(Body::Cancel(ClipboardCancel { sequence: request.sequence }))];
        }
        let mut actions = Vec::new();
        for mime in &request.mimes {
            let Some((_, data)) = content.formats.iter().find(|(offered, _)| offered == mime) else {
                continue;
            };
            if data.is_empty() {
                actions.push(send(Body::Chunk(ClipboardChunk {
                    sequence: *sequence,
                    mime: mime.clone(),
                    offset: 0,
                    data: Vec::new(),
                    last: true,
                })));
                continue;
            }
            let chunk_count = data.len().div_ceil(CHUNK_SIZE);
            for (index, chunk) in data.chunks(CHUNK_SIZE).enumerate() {
                actions.push(send(Body::Chunk(ClipboardChunk {
                    sequence: *sequence,
                    mime: mime.clone(),
                    offset: (index * CHUNK_SIZE) as u64,
                    data: chunk.to_vec(),
                    last: index + 1 == chunk_count,
                })));
            }
        }
        actions
    }

    fn remote_chunk(&mut self, chunk: ClipboardChunk) -> Vec<SyncAction> {
        let Some(transfer) = self.incoming.as_mut() else {
            return Vec::new();
        };
        if transfer.sequence != chunk.sequence {
            return Vec::new();
        }
        let Some(format) = transfer.formats.get_mut(&chunk.mime) else {
            return Vec::new();
        };
        let fits = chunk.offset == format.data.len() as u64
            && format.data.len() as u64 + chunk.data.len() as u64 <= format.expected;
        if format.complete || !fits {
            // A chunk out of order or beyond the offered size ends this transfer.
            return self.cancel_incoming_with_notice();
        }
        format.data.extend_from_slice(&chunk.data);
        if !chunk.last {
            return Vec::new();
        }
        if format.data.len() as u64 != format.expected {
            return self.cancel_incoming_with_notice();
        }
        format.complete = true;
        vec![SyncAction::FormatReady { sequence: chunk.sequence, mime: chunk.mime, data: format.data.clone() }]
    }

    fn remote_cancel(&mut self, cancel: ClipboardCancel) -> Vec<SyncAction> {
        match &self.incoming {
            Some(transfer) if transfer.sequence == cancel.sequence => {
                self.incoming = None;
                vec![SyncAction::TransferCancelled { sequence: cancel.sequence }]
            }
            _ => Vec::new(),
        }
    }

    /// Ends an unfinished incoming transfer before a newer offer replaces it.
    fn cancel_incoming(&mut self) -> Vec<SyncAction> {
        match self.incoming.take() {
            Some(transfer) if transfer.formats.values().any(|format| !format.complete) => {
                vec![SyncAction::TransferCancelled { sequence: transfer.sequence }]
            }
            _ => Vec::new(),
        }
    }

    /// Ends the incoming transfer and tells the remote side to stop sending.
    fn cancel_incoming_with_notice(&mut self) -> Vec<SyncAction> {
        let Some(transfer) = self.incoming.take() else {
            return Vec::new();
        };
        vec![
            send(Body::Cancel(ClipboardCancel { sequence: transfer.sequence })),
            SyncAction::TransferCancelled { sequence: transfer.sequence },
        ]
    }
}

fn send(body: Body) -> SyncAction {
    SyncAction::Send(ClipboardMessage { body: Some(body) })
}
