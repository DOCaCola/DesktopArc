// SPDX-License-Identifier: MPL-2.0

//! Client for VDD's command pipe. VDD reads commands as UTF-16 text and
//! answers in UTF-16, which spike S0 confirms against the release in use.

use std::io::{Read, Write};

use crate::{DisplayError, PIPE_NAME};

/// Sends one command and returns VDD's answer.
pub fn command(text: &str) -> Result<String, DisplayError> {
    let mut pipe = std::fs::OpenOptions::new().read(true).write(true).open(PIPE_NAME)?;
    let bytes: Vec<u8> = text.encode_utf16().flat_map(u16::to_le_bytes).collect();
    pipe.write_all(&bytes)?;
    let mut answer = vec![0u8; 4096];
    let len = pipe.read(&mut answer)?;
    let units: Vec<u16> = answer[..len].chunks_exact(2).map(|pair| u16::from_le_bytes([pair[0], pair[1]])).collect();
    Ok(String::from_utf16_lossy(&units).trim_end_matches('\0').trim().to_string())
}

/// Checks that the driver runs.
pub fn ping() -> Result<(), DisplayError> {
    let answer = command("PING")?;
    if answer.contains("PONG") { Ok(()) } else { Err(DisplayError::PipeAnswer(answer)) }
}

/// Reinitializes the adapter, which re-reads the settings file and re-creates every monitor.
pub fn reload_driver() -> Result<(), DisplayError> {
    command("RELOAD_DRIVER").map(|_| ())
}
