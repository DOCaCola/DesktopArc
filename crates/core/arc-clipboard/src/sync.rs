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
    /// A chunk of a remote offer arrived, with the bytes of the requested
    /// formats so far. The total is 0 while a size is unknown, for an on-demand offer.
    Receiving { sequence: u64, mimes: Vec<String>, bytes: u64, total_bytes: u64 },
    /// Every requested format of a remote offer arrived.
    TransferFinished { sequence: u64 },
    /// The transfer of a remote offer ended without data, for a newer offer or a cancel.
    TransferCancelled { sequence: u64 },
    /// The remote side pastes formats of an on-demand offer. The platform
    /// reads them from the local clipboard and passes them to
    /// [`ClipboardSync::local_read`].
    ReadLocal { sequence: u64, mimes: Vec<String> },
}

#[derive(Debug)]
struct IncomingFormat {
    /// The offered size, unknown for on-demand offers.
    expected: Option<u64>,
    data: Vec<u8>,
    requested: bool,
    complete: bool,
}

#[derive(Debug)]
struct IncomingTransfer {
    sequence: u64,
    formats: HashMap<String, IncomingFormat>,
}

impl IncomingTransfer {
    fn progress(&self) -> SyncAction {
        let requested: Vec<(&String, &IncomingFormat)> =
            self.formats.iter().filter(|(_, format)| format.requested).collect();
        let mut mimes: Vec<String> = requested.iter().map(|(mime, _)| (*mime).clone()).collect();
        mimes.sort();
        let bytes = requested.iter().map(|(_, format)| format.data.len() as u64).sum();
        let total_bytes = requested.iter().map(|(_, format)| format.expected).sum::<Option<u64>>().unwrap_or(0);
        SyncAction::Receiving { sequence: self.sequence, mimes, bytes, total_bytes }
    }

    fn is_complete(&self) -> bool {
        self.formats.values().filter(|format| format.requested).all(|format| format.complete)
    }
}

/// What this side offered last.
#[derive(Debug)]
enum Outgoing {
    /// Content read at the time of the offer.
    Content(LocalContent),
    /// Formats the platform reads only when the remote side requests them.
    OnDemand(Vec<String>),
}

/// Clipboard state of one side of a session.
///
/// Sequence numbers count each side's own offers. A request refers to the
/// receiver's offer, and chunks and cancels refer to the sender's offer.
///
/// An on-demand offer names formats without data. The target places them
/// as delayed formats and requests one only when a paste needs it, so a
/// Mac reads its pasteboard at the moment the user pastes on the remote
/// side, design document 12.
#[derive(Debug)]
pub struct ClipboardSync {
    settings: ClipboardSettings,
    next_sequence: u64,
    outgoing: Option<(u64, Outgoing)>,
    incoming: Option<IncomingTransfer>,
    /// The latest remote offer while receiving is off, for [`ClipboardSync::accept_held_remote`].
    held: Option<ClipboardOffer>,
    /// Formats the remote clipboard holds as far as this side knows, from
    /// this side's last offer or from the data of the remote side's last offer.
    remote_holds: Vec<(String, Vec<u8>)>,
}

impl ClipboardSync {
    pub fn new(settings: ClipboardSettings) -> ClipboardSync {
        ClipboardSync {
            settings,
            next_sequence: 1,
            outgoing: None,
            incoming: None,
            held: None,
            remote_holds: Vec::new(),
        }
    }

    pub fn set_settings(&mut self, settings: ClipboardSettings) {
        self.settings = settings;
    }

    /// The local clipboard changed. The platform layer skips changes it made
    /// itself when it placed remote formats, so they never echo back.
    /// Content the remote clipboard already holds is skipped too. Another
    /// clipboard tool that copies between the same two computers puts it
    /// there, and offering it again would start a loop between both tools.
    pub fn local_changed(&mut self, content: LocalContent) -> Vec<SyncAction> {
        if !self.settings.send {
            self.outgoing = None;
            return Vec::new();
        }
        if !content.formats.is_empty() && content.formats.iter().all(|format| self.remote_holds.contains(format)) {
            return Vec::new();
        }
        self.send_local(content)
    }

    /// Offers local content whatever the send direction, for a command that
    /// sends the clipboard once. The sensitive setting and the size limit still apply.
    pub fn send_local(&mut self, content: LocalContent) -> Vec<SyncAction> {
        if content.sensitive && !self.settings.sync_sensitive {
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
        let offered =
            formats.iter().map(|(mime, data)| ClipboardFormat { mime: mime.clone(), size: data.len() as u64 });
        let offer = self.next_offer(offered.collect(), content.sensitive, false);
        self.remote_holds = formats.clone();
        self.outgoing =
            Some((offer.sequence, Outgoing::Content(LocalContent { formats, sensitive: content.sensitive })));
        vec![send(Body::Offer(offer))]
    }

    /// The local clipboard changed to content that the platform may read
    /// only when the remote side pastes it. Sends an on-demand offer.
    pub fn local_offered(&mut self, mimes: Vec<String>, sensitive: bool) -> Vec<SyncAction> {
        if !self.settings.send || mimes.is_empty() || (sensitive && !self.settings.sync_sensitive) {
            self.outgoing = None;
            return Vec::new();
        }
        let offered = mimes.iter().map(|mime| ClipboardFormat { mime: mime.clone(), size: 0 }).collect();
        let offer = self.next_offer(offered, sensitive, true);
        self.remote_holds.clear();
        self.outgoing = Some((offer.sequence, Outgoing::OnDemand(mimes)));
        vec![send(Body::Offer(offer))]
    }

    /// The platform read the formats of a [`SyncAction::ReadLocal`]. Sends
    /// the ones within the size limit, or a cancel when none is left, for
    /// example because the clipboard changed meanwhile.
    pub fn local_read(&mut self, sequence: u64, content: LocalContent) -> Vec<SyncAction> {
        let Some((offered, Outgoing::OnDemand(_))) = &self.outgoing else {
            return Vec::new();
        };
        if *offered != sequence {
            return Vec::new();
        }
        let actions: Vec<SyncAction> = content
            .formats
            .into_iter()
            .filter(|(_, data)| data.len() as u64 <= self.settings.max_format_bytes)
            .flat_map(|(mime, data)| chunks(sequence, &mime, &data))
            .collect();
        if actions.is_empty() {
            return vec![send(Body::Cancel(ClipboardCancel { sequence }))];
        }
        actions
    }

    /// A paste needs a delayed format. Requests it when the remote offer
    /// was on demand. Formats of other offers are already on their way.
    pub fn format_needed(&mut self, sequence: u64, mime: &str) -> Vec<SyncAction> {
        let Some(transfer) = self.incoming.as_mut().filter(|transfer| transfer.sequence == sequence) else {
            return Vec::new();
        };
        let Some(format) = transfer.formats.get_mut(mime).filter(|format| !format.requested) else {
            return Vec::new();
        };
        format.requested = true;
        vec![send(Body::Request(ClipboardRequest { sequence, mimes: vec![mime.to_string()] }))]
    }

    /// Takes the latest remote offer that arrived while receiving was off,
    /// for a command that gets the remote clipboard once.
    pub fn accept_held_remote(&mut self) -> Vec<SyncAction> {
        let Some(offer) = self.held.take() else {
            return Vec::new();
        };
        let mut actions = self.cancel_incoming();
        actions.extend(self.place(offer));
        actions
    }

    /// Forgets offers and transfers when the session continues on a new
    /// connection, where the remote side's state may be gone.
    pub fn reset(&mut self) -> Vec<SyncAction> {
        self.outgoing = None;
        self.held = None;
        self.remote_holds.clear();
        self.cancel_incoming()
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

    fn next_offer(&mut self, formats: Vec<ClipboardFormat>, sensitive: bool, on_demand: bool) -> ClipboardOffer {
        let sequence = self.next_sequence;
        self.next_sequence += 1;
        ClipboardOffer { sequence, formats, sensitive, on_demand }
    }

    fn remote_offer(&mut self, offer: ClipboardOffer) -> Vec<SyncAction> {
        let mut actions = self.cancel_incoming();
        self.remote_holds.clear();
        if self.settings.receive {
            self.held = None;
            actions.extend(self.place(offer));
        } else {
            self.held = Some(offer);
        }
        actions
    }

    /// Places a remote offer as delayed formats and requests the data of
    /// offers that are not on demand.
    fn place(&mut self, offer: ClipboardOffer) -> Vec<SyncAction> {
        if offer.sensitive && !self.settings.sync_sensitive {
            return Vec::new();
        }
        let on_demand = offer.on_demand;
        let formats: HashMap<String, IncomingFormat> = offer
            .formats
            .into_iter()
            .filter(|format| on_demand || format.size <= self.settings.max_format_bytes)
            .map(|format| {
                let expected = (!on_demand).then_some(format.size);
                let incoming = IncomingFormat {
                    expected,
                    data: Vec::with_capacity(expected.unwrap_or(0) as usize),
                    requested: !on_demand,
                    complete: false,
                };
                (format.mime, incoming)
            })
            .collect();
        if formats.is_empty() {
            return Vec::new();
        }
        let mimes: Vec<String> = formats.keys().cloned().collect();
        let mut actions = vec![SyncAction::PlaceDelayed {
            sequence: offer.sequence,
            mimes: mimes.clone(),
            sensitive: offer.sensitive,
        }];
        if !on_demand {
            actions.push(send(Body::Request(ClipboardRequest { sequence: offer.sequence, mimes })));
        }
        self.incoming = Some(IncomingTransfer { sequence: offer.sequence, formats });
        actions
    }

    fn remote_request(&mut self, request: ClipboardRequest) -> Vec<SyncAction> {
        match &self.outgoing {
            Some((sequence, Outgoing::Content(content))) if *sequence == request.sequence => request
                .mimes
                .iter()
                .filter_map(|mime| content.formats.iter().find(|(offered, _)| offered == mime))
                .flat_map(|(mime, data)| chunks(*sequence, mime, data))
                .collect(),
            Some((sequence, Outgoing::OnDemand(offered))) if *sequence == request.sequence => {
                let mimes: Vec<String> = request.mimes.into_iter().filter(|mime| offered.contains(mime)).collect();
                if mimes.is_empty() {
                    return vec![send(Body::Cancel(ClipboardCancel { sequence: request.sequence }))];
                }
                vec![SyncAction::ReadLocal { sequence: request.sequence, mimes }]
            }
            _ => vec![send(Body::Cancel(ClipboardCancel { sequence: request.sequence }))],
        }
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
        let limit = format.expected.unwrap_or(self.settings.max_format_bytes);
        let fits =
            chunk.offset == format.data.len() as u64 && format.data.len() as u64 + chunk.data.len() as u64 <= limit;
        if format.complete || !fits {
            // A chunk out of order or beyond the offered size ends this transfer.
            return self.cancel_incoming_with_notice();
        }
        format.data.extend_from_slice(&chunk.data);
        if !chunk.last {
            return vec![transfer.progress()];
        }
        if format.expected.is_some_and(|expected| format.data.len() as u64 != expected) {
            return self.cancel_incoming_with_notice();
        }
        format.complete = true;
        let data = format.data.clone();
        self.remote_holds.push((chunk.mime.clone(), data.clone()));
        let mut actions =
            vec![transfer.progress(), SyncAction::FormatReady { sequence: chunk.sequence, mime: chunk.mime, data }];
        if transfer.is_complete() {
            actions.push(SyncAction::TransferFinished { sequence: chunk.sequence });
        }
        actions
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

/// Splits one format into chunks. Empty data still sends one last chunk.
fn chunks(sequence: u64, mime: &str, data: &[u8]) -> Vec<SyncAction> {
    if data.is_empty() {
        return vec![send(Body::Chunk(ClipboardChunk {
            sequence,
            mime: mime.to_string(),
            offset: 0,
            data: Vec::new(),
            last: true,
        }))];
    }
    let chunk_count = data.len().div_ceil(CHUNK_SIZE);
    data.chunks(CHUNK_SIZE)
        .enumerate()
        .map(|(index, chunk)| {
            send(Body::Chunk(ClipboardChunk {
                sequence,
                mime: mime.to_string(),
                offset: (index * CHUNK_SIZE) as u64,
                data: chunk.to_vec(),
                last: index + 1 == chunk_count,
            }))
        })
        .collect()
}

fn send(body: Body) -> SyncAction {
    SyncAction::Send(ClipboardMessage { body: Some(body) })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{DEFAULT_MAX_FORMAT_BYTES, MIME_HTML, MIME_TEXT};

    fn settings() -> ClipboardSettings {
        ClipboardSettings {
            send: true,
            receive: true,
            max_format_bytes: DEFAULT_MAX_FORMAT_BYTES,
            sync_sensitive: false,
        }
    }

    /// Passes the messages in `actions` to the other side. Returns that
    /// side's answer and the actions that stay with the sending side.
    fn deliver(actions: Vec<SyncAction>, to: &mut ClipboardSync) -> (Vec<SyncAction>, Vec<SyncAction>) {
        let mut answer = Vec::new();
        let mut local = Vec::new();
        for action in actions {
            match action {
                SyncAction::Send(message) => answer.extend(to.handle_remote(message)),
                other => local.push(other),
            }
        }
        (answer, local)
    }

    fn text(data: &[u8]) -> LocalContent {
        LocalContent { formats: vec![(MIME_TEXT.into(), data.to_vec())], sensitive: false }
    }

    #[test]
    fn on_demand_offers_transfer_only_the_pasted_format() {
        let mut mac = ClipboardSync::new(settings());
        let mut windows = ClipboardSync::new(settings());

        let (placed, _) = deliver(mac.local_offered(vec![MIME_TEXT.into(), MIME_HTML.into()], false), &mut windows);
        assert!(matches!(&placed[..], [SyncAction::PlaceDelayed { sequence: 1, .. }]));

        let request = windows.format_needed(1, MIME_TEXT);
        assert!(windows.format_needed(1, MIME_TEXT).is_empty());
        let (read, _) = deliver(request, &mut mac);
        assert_eq!(read, vec![SyncAction::ReadLocal { sequence: 1, mimes: vec![MIME_TEXT.into()] }]);

        let (ready, _) = deliver(mac.local_read(1, text(b"copied")), &mut windows);
        assert_eq!(
            ready,
            vec![
                SyncAction::Receiving { sequence: 1, mimes: vec![MIME_TEXT.into()], bytes: 6, total_bytes: 0 },
                SyncAction::FormatReady { sequence: 1, mime: MIME_TEXT.into(), data: b"copied".to_vec() },
                SyncAction::TransferFinished { sequence: 1 },
            ]
        );
    }

    #[test]
    fn an_empty_read_cancels_the_paste() {
        let mut mac = ClipboardSync::new(settings());
        let mut windows = ClipboardSync::new(settings());
        deliver(mac.local_offered(vec![MIME_TEXT.into()], false), &mut windows);
        deliver(windows.format_needed(1, MIME_TEXT), &mut mac);

        let (cancelled, _) = deliver(mac.local_read(1, LocalContent::default()), &mut windows);
        assert_eq!(cancelled, vec![SyncAction::TransferCancelled { sequence: 1 }]);
    }

    #[test]
    fn offers_wait_while_receiving_is_off() {
        let mut host = ClipboardSync::new(settings());
        let mut client = ClipboardSync::new(ClipboardSettings { receive: false, ..settings() });

        let (placed, _) = deliver(host.local_changed(text(b"host")), &mut client);
        assert!(placed.is_empty());

        let (chunks, local) = deliver(client.accept_held_remote(), &mut host);
        assert!(matches!(&local[..], [SyncAction::PlaceDelayed { sequence: 1, .. }]));
        let (ready, _) = deliver(chunks, &mut client);
        assert_eq!(
            ready,
            vec![
                SyncAction::Receiving { sequence: 1, mimes: vec![MIME_TEXT.into()], bytes: 4, total_bytes: 4 },
                SyncAction::FormatReady { sequence: 1, mime: MIME_TEXT.into(), data: b"host".to_vec() },
                SyncAction::TransferFinished { sequence: 1 },
            ]
        );
        assert!(client.accept_held_remote().is_empty());
    }

    #[test]
    fn content_the_remote_side_holds_is_not_offered_again() {
        let mut mac = ClipboardSync::new(settings());
        let mut windows = ClipboardSync::new(settings());
        let (request, _) = deliver(mac.local_changed(text(b"copied")), &mut windows);
        let (chunks, _) = deliver(request, &mut mac);
        deliver(chunks, &mut windows);

        // Another clipboard tool copies the same text back on either side.
        assert!(mac.local_changed(text(b"copied")).is_empty());
        assert!(windows.local_changed(text(b"copied")).is_empty());

        // Once the remote side offered something else, the text goes out again.
        deliver(windows.local_changed(text(b"other")), &mut mac);
        assert!(!mac.local_changed(text(b"copied")).is_empty());
    }
}
