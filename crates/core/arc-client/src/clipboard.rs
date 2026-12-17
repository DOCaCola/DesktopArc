// SPDX-License-Identifier: MPL-2.0

//! Clipboard sharing in the session thread, design document 12.
//!
//! The client reports its clipboard changes, and [`ClipboardSync`] turns
//! them into offers and transfers on the clipboard channel. Host offers
//! reach the client as delayed formats, whose data follows in the background.
//! Changes before the sign-in or during a reconnect wait, and the latest one
//! goes out once the session signs in.
//!
//! Files on the client's clipboard travel as a list of the files channel,
//! design document 16. The transfer thread lists them and adds the list as
//! one more format before the content reaches [`ClipboardSync`].

use anyhow::Context;
use arc_clipboard::{ClipboardSettings, ClipboardSync, LocalContent, MIME_TEXT, SyncAction, text};
use arc_proto::Message;
use arc_proto::v1::ClipboardMessage;
use arc_proto::v1::clipboard_message::Body;

/// Which clipboard content crosses between this client and the host. The
/// host owner's settings can restrict it further.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct ClipboardOptions {
    pub send_to_host: bool,
    pub receive_from_host: bool,
    /// Formats above this size stay out of offers.
    pub max_format_bytes: u64,
    /// Content that password managers mark as sensitive crosses at all.
    pub sync_sensitive: bool,
}

impl From<ClipboardOptions> for ClipboardSettings {
    fn from(options: ClipboardOptions) -> ClipboardSettings {
        ClipboardSettings {
            send: options.send_to_host,
            receive: options.receive_from_host,
            max_format_bytes: options.max_format_bytes,
            sync_sensitive: options.sync_sensitive,
        }
    }
}

/// One clipboard format as a MIME type, for example UTF-8 text as `text/plain`.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Record)]
pub struct ClipboardData {
    pub mime: String,
    pub data: Vec<u8>,
}

/// How a clipboard transfer goes, for a progress display.
#[derive(Clone, Debug, PartialEq, Eq, uniffi::Enum)]
pub enum ClipboardTransferUpdate {
    /// The formats on their way as MIME types, and their bytes that reached
    /// the other side. The total is 0 while it is unknown, for formats the
    /// host offered on demand.
    Progress {
        mimes: Vec<String>,
        bytes: u64,
        total_bytes: u64,
    },
    Finished,
    /// The transfer ended early, for a newer offer or a lost connection.
    Cancelled,
}

pub(crate) enum ClipboardRequest {
    /// The client's clipboard changed and the client read its content.
    Changed { formats: Vec<ClipboardData>, sensitive: bool },
    /// The client's clipboard changed, and the client reads the content only when the host pastes it.
    TypesChanged { mimes: Vec<String>, sensitive: bool },
    /// Offers the client's clipboard once, whatever the send direction.
    Send { formats: Vec<ClipboardData>, sensitive: bool },
    /// The content the host asked for with `on_clipboard_read`.
    Read { sequence: u64, formats: Vec<ClipboardData> },
    /// A paste on the client needs a format of the host's offer.
    FormatNeeded { sequence: u64, mime: String },
    /// Takes the host's latest offer while receiving is off.
    GetHost,
}

impl ClipboardRequest {
    /// Whether the client's own clipboard changed, as opposed to an answer or a wish for the host's content.
    pub(crate) fn is_local_change(&self) -> bool {
        matches!(
            self,
            ClipboardRequest::Changed { .. } | ClipboardRequest::TypesChanged { .. } | ClipboardRequest::Send { .. }
        )
    }

    /// Adds a format to content the client read, such as the list of its copied files.
    pub(crate) fn add_format(&mut self, format: ClipboardData) {
        match self {
            ClipboardRequest::Changed { formats, .. }
            | ClipboardRequest::Send { formats, .. }
            | ClipboardRequest::Read { formats, .. } => formats.push(format),
            ClipboardRequest::TypesChanged { .. }
            | ClipboardRequest::FormatNeeded { .. }
            | ClipboardRequest::GetHost => unreachable!("only content the client read carries files"),
        }
    }
}

pub(crate) struct Clipboard {
    sync: ClipboardSync,
    signed_in: bool,
    /// The latest offer the client made before the session signed in.
    unsent: Option<ClipboardRequest>,
}

impl Clipboard {
    pub(crate) fn new(options: ClipboardOptions) -> Clipboard {
        Clipboard { sync: ClipboardSync::new(options.into()), signed_in: false, unsent: None }
    }

    pub(crate) fn set_options(&mut self, options: ClipboardOptions) {
        self.sync.set_settings(options.into());
    }

    pub(crate) fn request(&mut self, request: ClipboardRequest) -> Vec<SyncAction> {
        if !self.signed_in {
            if request.is_local_change() {
                self.unsent = Some(request);
            }
            return Vec::new();
        }
        match request {
            ClipboardRequest::Changed { formats, sensitive } => {
                self.sync.local_changed(local_content(formats, sensitive))
            }
            ClipboardRequest::TypesChanged { mimes, sensitive } => self.sync.local_offered(mimes, sensitive),
            ClipboardRequest::Send { formats, sensitive } => self.sync.send_local(local_content(formats, sensitive)),
            ClipboardRequest::Read { sequence, formats } => {
                self.sync.local_read(sequence, local_content(formats, false))
            }
            ClipboardRequest::FormatNeeded { sequence, mime } => self.sync.format_needed(sequence, &mime),
            ClipboardRequest::GetHost => self.sync.accept_held_remote(),
        }
    }

    /// The session signed in, so offers can go out.
    pub(crate) fn signed_in(&mut self) -> Vec<SyncAction> {
        self.signed_in = true;
        match self.unsent.take() {
            Some(request) => self.request(request),
            None => Vec::new(),
        }
    }

    /// The connection dropped. Transfers end, and offers wait for the resumed sign-in.
    pub(crate) fn connection_lost(&mut self) -> Vec<SyncAction> {
        self.signed_in = false;
        self.sync.reset()
    }

    pub(crate) fn host_message(&mut self, data: &[u8]) -> anyhow::Result<Vec<SyncAction>> {
        let message = ClipboardMessage::decode(data).context("a clipboard message from the host does not decode")?;
        Ok(self.sync.handle_remote(message))
    }
}

/// Text travels with LF line endings.
fn local_content(formats: Vec<ClipboardData>, sensitive: bool) -> LocalContent {
    let formats = formats
        .into_iter()
        .map(|format| match format.mime.as_str() {
            MIME_TEXT => (format.mime, text::to_wire(&String::from_utf8_lossy(&format.data)).into_bytes()),
            _ => (format.mime, format.data),
        })
        .collect();
    LocalContent { formats, sensitive }
}

/// Follows the client's clipboard data to the host. The transport reports
/// the bytes of the clipboard channel that the host has not acknowledged
/// yet, and positions count the bytes of every message this connection
/// handed to the channel.
#[derive(Default)]
pub(crate) struct ClipboardDelivery {
    handed: u64,
    transfer: Option<OutgoingTransfer>,
}

/// The chunks of one offer, between two positions of the clipboard channel.
struct OutgoingTransfer {
    sequence: u64,
    mimes: Vec<String>,
    start: u64,
    end: u64,
}

impl ClipboardDelivery {
    /// Counts a message handed to the clipboard channel. Chunks belong to
    /// the transfer of their offer, and a newer offer's chunks start a new one.
    pub(crate) fn handed(&mut self, message: &ClipboardMessage, size: usize) {
        let start = self.handed;
        self.handed += size as u64;
        let Some(Body::Chunk(chunk)) = &message.body else {
            return;
        };
        let transfer = match &mut self.transfer {
            Some(transfer) if transfer.sequence == chunk.sequence => transfer,
            _ => self.transfer.insert(OutgoingTransfer {
                sequence: chunk.sequence,
                mimes: Vec::new(),
                start,
                end: start,
            }),
        };
        transfer.end = self.handed;
        if !transfer.mimes.contains(&chunk.mime) {
            transfer.mimes.push(chunk.mime.clone());
        }
    }

    pub(crate) fn is_running(&self) -> bool {
        self.transfer.is_some()
    }

    /// The transfer's progress while the channel holds this many
    /// unacknowledged bytes, followed by its end once the host acknowledged all of it.
    pub(crate) fn progress(&mut self, backlog: u64) -> Vec<(u64, ClipboardTransferUpdate)> {
        let Some(transfer) = &self.transfer else {
            return Vec::new();
        };
        let acknowledged = self.handed - backlog;
        let total_bytes = transfer.end - transfer.start;
        let bytes = acknowledged.saturating_sub(transfer.start).min(total_bytes);
        let sequence = transfer.sequence;
        let progress = ClipboardTransferUpdate::Progress { mimes: transfer.mimes.clone(), bytes, total_bytes };
        if bytes < total_bytes {
            return vec![(sequence, progress)];
        }
        self.transfer = None;
        vec![(sequence, progress), (sequence, ClipboardTransferUpdate::Finished)]
    }

    /// The connection dropped with its transport. Returns the sequence of the transfer that ends with it.
    pub(crate) fn connection_lost(&mut self) -> Option<u64> {
        self.handed = 0;
        self.transfer.take().map(|transfer| transfer.sequence)
    }
}
