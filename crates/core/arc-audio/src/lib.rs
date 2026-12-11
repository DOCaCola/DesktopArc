// SPDX-License-Identifier: MPL-2.0

//! Opus encoding and decoding with 10 ms frames at 48 kHz, design document 13.

pub const SAMPLE_RATE: u32 = 48_000;

/// Samples per channel in one 10 ms frame.
pub const FRAME_SAMPLES: usize = 480;

/// Largest Opus packet DesktopArc produces. Opus packets never exceed 1275
/// bytes per frame.
const MAX_PACKET: usize = 1500;

#[derive(Debug, thiserror::Error)]
pub enum AudioError {
    #[error("Opus failed: {0}")]
    Opus(#[from] opus::Error),
    #[error("unsupported channel count {0}")]
    Channels(u16),
}

/// Default bitrates for host sound, design document 13.
pub const HOST_SOUND_KBPS: u32 = 128;
pub const HOST_SOUND_HIGH_KBPS: u32 = 256;

fn opus_channels(channels: u16) -> Result<opus::Channels, AudioError> {
    match channels {
        1 => Ok(opus::Channels::Mono),
        2 => Ok(opus::Channels::Stereo),
        other => Err(AudioError::Channels(other)),
    }
}

/// Encodes interleaved f32 samples at 48 kHz into 10 ms Opus packets. Input of
/// any length is buffered until a whole frame is available.
pub struct OpusEncoder {
    encoder: opus::Encoder,
    channels: usize,
    pending: Vec<f32>,
}

impl OpusEncoder {
    pub fn new(channels: u16, bitrate_kbps: u32) -> Result<OpusEncoder, AudioError> {
        let mut encoder = opus::Encoder::new(SAMPLE_RATE, opus_channels(channels)?, opus::Application::LowDelay)?;
        encoder.set_bitrate(opus::Bitrate::Bits(bitrate_kbps as i32 * 1000))?;
        Ok(OpusEncoder { encoder, channels: channels as usize, pending: Vec::new() })
    }

    pub fn set_bitrate(&mut self, bitrate_kbps: u32) -> Result<(), AudioError> {
        self.encoder.set_bitrate(opus::Bitrate::Bits(bitrate_kbps as i32 * 1000))?;
        Ok(())
    }

    /// Adds samples and returns every packet that became complete.
    pub fn push(&mut self, interleaved: &[f32]) -> Result<Vec<Vec<u8>>, AudioError> {
        self.pending.extend_from_slice(interleaved);
        let frame_len = FRAME_SAMPLES * self.channels;
        let mut packets = Vec::new();
        while self.pending.len() >= frame_len {
            let mut packet = vec![0u8; MAX_PACKET];
            let len = self.encoder.encode_float(&self.pending[..frame_len], &mut packet)?;
            packet.truncate(len);
            packets.push(packet);
            self.pending.drain(..frame_len);
        }
        Ok(packets)
    }
}

/// Decodes Opus packets into interleaved f32 samples at 48 kHz.
pub struct OpusDecoder {
    decoder: opus::Decoder,
    channels: usize,
}

impl OpusDecoder {
    pub fn new(channels: u16) -> Result<OpusDecoder, AudioError> {
        Ok(OpusDecoder {
            decoder: opus::Decoder::new(SAMPLE_RATE, opus_channels(channels)?)?,
            channels: channels as usize,
        })
    }

    /// Decodes one packet. An empty packet asks Opus to conceal a lost frame.
    pub fn decode(&mut self, packet: &[u8]) -> Result<Vec<f32>, AudioError> {
        // 120 ms is the longest frame Opus defines.
        let mut output = vec![0f32; SAMPLE_RATE as usize / 1000 * 120 * self.channels];
        let samples = self.decoder.decode_float(packet, &mut output, false)?;
        output.truncate(samples * self.channels);
        Ok(output)
    }
}

/// Converts interleaved samples from `source_channels` to stereo, which
/// DesktopArc sends until multichannel sound arrives. Mono is duplicated and
/// extra channels are dropped, keeping front left and front right.
pub fn to_stereo(samples: &[f32], source_channels: usize) -> Vec<f32> {
    match source_channels {
        2 => samples.to_vec(),
        1 => samples.iter().flat_map(|&sample| [sample, sample]).collect(),
        channels => samples.chunks_exact(channels).flat_map(|frame| [frame[0], frame[1]]).collect(),
    }
}
