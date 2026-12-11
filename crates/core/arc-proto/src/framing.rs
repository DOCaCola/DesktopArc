// SPDX-License-Identifier: MPL-2.0

//! Length-prefixed protobuf framing for byte streams, used on the pipes
//! between arc-host and arc-agent. Each frame is a little-endian u32 length
//! followed by the encoded message.

use std::io::{self, Read, Write};

use prost::Message;

/// Largest frame accepted from a stream. Clipboard chunks are 64 KB and cursor
/// shapes stay far below this.
pub const MAX_FRAME_LEN: usize = 4 * 1024 * 1024;

#[derive(Debug, thiserror::Error)]
pub enum FramingError {
    #[error("stream I/O failed: {0}")]
    Io(#[from] io::Error),
    #[error("frame of {0} bytes exceeds the limit")]
    TooLarge(usize),
    #[error("frame does not decode: {0}")]
    Decode(#[from] prost::DecodeError),
}

/// Writes one message as a length-prefixed frame.
pub fn write_message<W: Write, M: Message>(writer: &mut W, message: &M) -> Result<(), FramingError> {
    let len = message.encoded_len();
    if len > MAX_FRAME_LEN {
        return Err(FramingError::TooLarge(len));
    }
    let mut buffer = Vec::with_capacity(4 + len);
    buffer.extend_from_slice(&(len as u32).to_le_bytes());
    message.encode(&mut buffer).expect("a Vec grows to fit the message");
    writer.write_all(&buffer)?;
    writer.flush()?;
    Ok(())
}

/// Reads one length-prefixed frame. Returns `None` at the end of the stream.
pub fn read_message<R: Read, M: Message + Default>(reader: &mut R) -> Result<Option<M>, FramingError> {
    let mut len_bytes = [0u8; 4];
    match reader.read_exact(&mut len_bytes) {
        Ok(()) => {}
        Err(error) if error.kind() == io::ErrorKind::UnexpectedEof => return Ok(None),
        Err(error) => return Err(error.into()),
    }
    let len = u32::from_le_bytes(len_bytes) as usize;
    if len > MAX_FRAME_LEN {
        return Err(FramingError::TooLarge(len));
    }
    let mut body = vec![0u8; len];
    reader.read_exact(&mut body)?;
    Ok(Some(M::decode(body.as_slice())?))
}
