// SPDX-License-Identifier: MPL-2.0

//! Clipboard sharing, design document 12.
//!
//! A copy on one side becomes an offer on the other side. The target places
//! the offered formats on its clipboard as delayed formats and requests the
//! data in the background in 64 KB chunks. A newer offer cancels any
//! unfinished transfer. Both sides run the same [`ClipboardSync`].

pub mod html;
mod sync;
pub mod text;

pub use sync::{ClipboardSettings, ClipboardSync, LocalContent, SyncAction};

pub const MIME_TEXT: &str = "text/plain";
pub const MIME_HTML: &str = "text/html";
pub const MIME_RTF: &str = "text/rtf";
pub const MIME_PNG: &str = "image/png";
/// Files on the clipboard, as an encoded FileList of the files channel, design document 16.
pub const MIME_FILE_LIST: &str = "application/x-desktoparc-file-list";

/// Size of one data chunk on the clipboard channel.
pub const CHUNK_SIZE: usize = 64 * 1024;

/// Default size limit per format.
pub const DEFAULT_MAX_FORMAT_BYTES: u64 = 32 * 1024 * 1024;
