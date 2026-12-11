// SPDX-License-Identifier: MPL-2.0

//! Local IPC between the arc-host service and arc-agent, design documents 04 and 06.
//!
//! Commands and events travel on two one-way named pipes as length-prefixed
//! protobuf frames. A synchronous pipe handle serializes reads and writes, so
//! one pipe per direction lets each side read and write at the same time.
//! Encoded video and audio travel through a shared-memory ring. Every object
//! carries a security descriptor that admits SYSTEM only.

pub mod clock;
pub mod console;
pub mod pipe;
pub mod ring;
pub mod security;

#[derive(Debug, thiserror::Error)]
pub enum IpcError {
    #[error("Windows call failed: {0}")]
    Windows(#[from] windows::core::Error),
    #[error("I/O failed: {0}")]
    Io(#[from] std::io::Error),
    #[error("the agent did not connect in time")]
    ConnectTimeout,
    #[error("the process on the other end is {found}, expected {expected}")]
    WrongPeer { expected: u32, found: u32 },
    #[error("the shared ring is not initialized")]
    BadRing,
    #[error("the ring has no room for {0} bytes")]
    Full(usize),
    #[error("a record of {0} bytes exceeds half the ring")]
    TooLarge(usize),
}

/// Random part for object names, so names of one agent never collide with another's.
pub fn unique_suffix() -> String {
    format!("{}-{:016x}", std::process::id(), rand::random::<u64>())
}
