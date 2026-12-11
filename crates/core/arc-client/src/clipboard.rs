// SPDX-License-Identifier: MPL-2.0

//! Clipboard sharing in the session thread, design document 12.
//!
//! The client reports its clipboard changes, and [`ClipboardSync`] turns
//! them into offers and transfers on the clipboard channel. Host offers
//! reach the client as delayed formats, whose data follows in the background.
//! Changes before the sign-in or during a reconnect wait, and the latest one
//! goes out once the session signs in.

use anyhow::Context;
use arc_clipboard::{ClipboardSettings, ClipboardSync, LocalContent, MIME_TEXT, SyncAction, text};
use arc_proto::Message;
use arc_proto::v1::ClipboardMessage;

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
            if matches!(
                request,
                ClipboardRequest::Changed { .. }
                    | ClipboardRequest::TypesChanged { .. }
                    | ClipboardRequest::Send { .. }
            ) {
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
