// SPDX-License-Identifier: MPL-2.0

//! File transfer, design document 16.
//!
//! Files and folders travel one transfer at a time on the `files` channel.
//! The sender offers the entries, the receiver accepts or refuses, and the
//! data follows in 64 KB chunks while the receiver has acknowledged all but
//! 8 MB of it. Each file ends with its SHA-256, and the receiver renames a
//! file into place only when it matches. Clients and hosts run the same
//! [`FileTransfers`], which reads and writes the files itself.

mod incoming;
mod outgoing;
pub mod path;
mod transfers;

pub use incoming::ReceiveError;
pub use outgoing::SendError;
pub use transfers::{Direction, FileTransfers, ReceivePolicy, SharedFiles, TransferEvent, TransferId};

/// Size of one data chunk on the files channel.
pub const CHUNK_SIZE: usize = 64 * 1024;

/// Bytes a sender keeps on the way before the receiver acknowledges them.
pub const SEND_WINDOW: u64 = 8 * 1024 * 1024;

/// Bytes a receiver writes between two acknowledgments.
pub const ACK_INTERVAL: u64 = 1024 * 1024;
