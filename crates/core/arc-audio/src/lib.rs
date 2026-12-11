// SPDX-License-Identifier: MPL-2.0

//! Opus encoding and decoding with 10 ms frames at 48 kHz, design document 13.

mod multistream;

pub use multistream::{MultistreamDecoder, MultistreamLayout, SurroundEncoder};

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
    #[error("Opus failed with error code {0}")]
    Code(i32),
    #[error("unsupported channel count {0}")]
    Channels(u16),
}

/// Default bitrates for host sound, design document 13.
pub const HOST_SOUND_KBPS: u32 = 128;
pub const HOST_SOUND_HIGH_KBPS: u32 = 256;

/// Bitrate of host sound with this many channels, design document 13. Counts
/// other than 6 and 8 travel as stereo.
pub fn host_sound_kbps(channels: u32, high_quality: bool) -> u32 {
    match (channels, high_quality) {
        (8, false) => 448,
        (8, true) => 576,
        (6, false) => 320,
        (6, true) => 448,
        (_, false) => HOST_SOUND_KBPS,
        (_, true) => HOST_SOUND_HIGH_KBPS,
    }
}

/// Bitrate of the client's microphone, mono, design document 13.
pub const MICROPHONE_KBPS: u32 = 32;
/// Packet loss the microphone encoder plans for. In-band forward error
/// correction then carries a coarse copy of each frame in the next packet.
pub const MICROPHONE_EXPECTED_LOSS_PERCENT: i32 = 10;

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

    /// A mono encoder for speech with in-band forward error correction, for
    /// the microphone. Forward error correction needs the speech coder,
    /// which the low-delay application of `new` leaves out.
    pub fn microphone() -> Result<OpusEncoder, AudioError> {
        let mut encoder = opus::Encoder::new(SAMPLE_RATE, opus::Channels::Mono, opus::Application::Voip)?;
        encoder.set_bitrate(opus::Bitrate::Bits(MICROPHONE_KBPS as i32 * 1000))?;
        encoder.set_signal(opus::Signal::Voice)?;
        encoder.set_inband_fec(true)?;
        encoder.set_packet_loss_perc(MICROPHONE_EXPECTED_LOSS_PERCENT)?;
        Ok(OpusEncoder { encoder, channels: 1, pending: Vec::new() })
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

    /// Decodes one packet. An empty packet asks Opus to conceal one lost
    /// 10 ms frame, because Opus conceals as much as the output holds.
    pub fn decode(&mut self, packet: &[u8]) -> Result<Vec<f32>, AudioError> {
        // 120 ms is the longest frame Opus defines.
        let frame_capacity = if packet.is_empty() { FRAME_SAMPLES } else { SAMPLE_RATE as usize / 1000 * 120 };
        let mut output = vec![0f32; frame_capacity * self.channels];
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn microphone_packets_decode_to_mono_frames() {
        let mut encoder = OpusEncoder::microphone().unwrap();
        let tone: Vec<f32> = (0..FRAME_SAMPLES * 3)
            .map(|sample| (sample as f32 * 440.0 * std::f32::consts::TAU / SAMPLE_RATE as f32).sin() * 0.5)
            .collect();
        // Half a frame stays pending until the rest arrives.
        let packets = encoder.push(&tone[..FRAME_SAMPLES * 5 / 2]).unwrap();
        assert_eq!(packets.len(), 2);
        let packets = encoder.push(&tone[FRAME_SAMPLES * 5 / 2..]).unwrap();
        assert_eq!(packets.len(), 1);
        let mut decoder = OpusDecoder::new(1).unwrap();
        assert_eq!(decoder.decode(&packets[0]).unwrap().len(), FRAME_SAMPLES);
    }
}
