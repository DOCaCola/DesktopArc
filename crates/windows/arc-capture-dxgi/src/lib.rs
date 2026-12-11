// SPDX-License-Identifier: MPL-2.0

//! Capture on Windows hosts, design documents 04 and 11.
//!
//! The agent creates a D3D11 device on the adapter that owns the captured
//! output and duplicates the output with `DuplicateOutput1`. Each frame is
//! copied into a texture from a small pool and released at once. Pointer
//! position and shape arrive with the frames and are converted for the client.

pub mod desktop;
mod duplication;
pub mod pointer;

pub use duplication::{Captured, Duplicator, PointerPosition, adapter_luid_of};

#[derive(Debug, thiserror::Error)]
pub enum CaptureError {
    /// The desktop switched or the display mode changed. The agent
    /// re-attaches to the input desktop and opens the output again.
    #[error("desktop duplication lost access")]
    AccessLost,
    #[error("no output named {0}")]
    NoOutput(String),
    #[error("Windows call failed: {0}")]
    Windows(#[from] windows::core::Error),
}
