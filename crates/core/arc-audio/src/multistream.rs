// SPDX-License-Identifier: MPL-2.0

//! Opus multistream for surround sound, design document 13. A surround
//! stream packs several Opus streams into one packet, each carrying one or
//! two channels. Mapping family 1 gives channels in Vorbis order: front left,
//! center, front right, the side pair for 7.1, the rear pair, and the LFE
//! channel last.

use std::ptr::NonNull;

use opusic_sys::{
    OPUS_APPLICATION_RESTRICTED_LOWDELAY, OPUS_OK, OPUS_SET_BITRATE_REQUEST, OpusMSDecoder, OpusMSEncoder,
    opus_multistream_decode_float, opus_multistream_decoder_create, opus_multistream_decoder_destroy,
    opus_multistream_encode_float, opus_multistream_encoder_ctl, opus_multistream_encoder_destroy,
    opus_multistream_surround_encoder_create,
};

use crate::{AudioError, FRAME_SAMPLES, MAX_PACKET, SAMPLE_RATE};

/// Mapping family 1, the Vorbis channel order for 1 to 8 channels.
const VORBIS_MAPPING_FAMILY: i32 = 1;

/// How a multistream packet's streams map to channels. The host sends it to
/// the client in the control message AudioFormat.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct MultistreamLayout {
    pub channels: u8,
    pub streams: u8,
    pub coupled_streams: u8,
    /// The stream channel that feeds each output channel.
    pub mapping: Vec<u8>,
}

impl MultistreamLayout {
    /// Plain stereo Opus, one coupled stream.
    pub fn stereo() -> MultistreamLayout {
        MultistreamLayout { channels: 2, streams: 1, coupled_streams: 1, mapping: vec![0, 1] }
    }
}

fn check(code: i32) -> Result<i32, AudioError> {
    if code < OPUS_OK { Err(AudioError::Code(code)) } else { Ok(code) }
}

/// Encodes interleaved channels in Vorbis order at 48 kHz into 10 ms
/// multistream packets, buffering input until a whole frame is there.
pub struct SurroundEncoder {
    encoder: NonNull<OpusMSEncoder>,
    layout: MultistreamLayout,
    pending: Vec<f32>,
}

// libopus keeps no thread-local state, and the encoder is only used through &mut.
unsafe impl Send for SurroundEncoder {}

impl SurroundEncoder {
    pub fn new(channels: u8, bitrate_kbps: u32) -> Result<SurroundEncoder, AudioError> {
        let mut streams = 0;
        let mut coupled_streams = 0;
        let mut mapping = vec![0u8; channels as usize];
        let mut error = 0;
        // The out-parameters are sized for the channel count, as libopus requires.
        let encoder = unsafe {
            opus_multistream_surround_encoder_create(
                SAMPLE_RATE as i32,
                channels.into(),
                VORBIS_MAPPING_FAMILY,
                &mut streams,
                &mut coupled_streams,
                mapping.as_mut_ptr(),
                OPUS_APPLICATION_RESTRICTED_LOWDELAY,
                &mut error,
            )
        };
        check(error)?;
        let encoder = NonNull::new(encoder).ok_or(AudioError::Code(error))?;
        let layout =
            MultistreamLayout { channels, streams: streams as u8, coupled_streams: coupled_streams as u8, mapping };
        let mut surround = SurroundEncoder { encoder, layout, pending: Vec::new() };
        surround.set_bitrate(bitrate_kbps)?;
        Ok(surround)
    }

    /// The layout the decoder needs.
    pub fn layout(&self) -> &MultistreamLayout {
        &self.layout
    }

    pub fn set_bitrate(&mut self, bitrate_kbps: u32) -> Result<(), AudioError> {
        // OPUS_SET_BITRATE takes one opus_int32.
        check(unsafe {
            opus_multistream_encoder_ctl(self.encoder.as_ptr(), OPUS_SET_BITRATE_REQUEST, bitrate_kbps as i32 * 1000)
        })?;
        Ok(())
    }

    /// Adds samples and returns every packet that became complete.
    pub fn push(&mut self, interleaved: &[f32]) -> Result<Vec<Vec<u8>>, AudioError> {
        self.pending.extend_from_slice(interleaved);
        let frame_len = FRAME_SAMPLES * self.layout.channels as usize;
        let mut packets = Vec::new();
        while self.pending.len() >= frame_len {
            let mut packet = vec![0u8; MAX_PACKET * self.layout.streams as usize];
            // The input holds one whole frame and the packet buffer its stated size.
            let len = check(unsafe {
                opus_multistream_encode_float(
                    self.encoder.as_ptr(),
                    self.pending.as_ptr(),
                    FRAME_SAMPLES as i32,
                    packet.as_mut_ptr(),
                    packet.len() as i32,
                )
            })?;
            packet.truncate(len as usize);
            packets.push(packet);
            self.pending.drain(..frame_len);
        }
        Ok(packets)
    }
}

impl Drop for SurroundEncoder {
    fn drop(&mut self) {
        // The encoder came from libopus and is destroyed once.
        unsafe { opus_multistream_encoder_destroy(self.encoder.as_ptr()) };
    }
}

/// Decodes multistream packets into interleaved samples at 48 kHz, in the
/// channel order of the layout's mapping.
pub struct MultistreamDecoder {
    decoder: NonNull<OpusMSDecoder>,
    channels: usize,
}

// libopus keeps no thread-local state, and the decoder is only used through &mut.
unsafe impl Send for MultistreamDecoder {}

impl MultistreamDecoder {
    /// libopus checks the stream counts and the mapping.
    pub fn new(layout: &MultistreamLayout) -> Result<MultistreamDecoder, AudioError> {
        if layout.mapping.len() != layout.channels as usize {
            return Err(AudioError::Channels(layout.channels.into()));
        }
        let mut error = 0;
        // The mapping holds one entry per channel, checked above.
        let decoder = unsafe {
            opus_multistream_decoder_create(
                SAMPLE_RATE as i32,
                layout.channels.into(),
                layout.streams.into(),
                layout.coupled_streams.into(),
                layout.mapping.as_ptr(),
                &mut error,
            )
        };
        check(error)?;
        let decoder = NonNull::new(decoder).ok_or(AudioError::Code(error))?;
        Ok(MultistreamDecoder { decoder, channels: layout.channels as usize })
    }

    pub fn channels(&self) -> usize {
        self.channels
    }

    /// Decodes one packet. An empty packet asks Opus to conceal one lost
    /// 10 ms frame, because Opus conceals as much as the call asks for.
    pub fn decode(&mut self, packet: &[u8]) -> Result<Vec<f32>, AudioError> {
        // 120 ms is the longest frame Opus defines.
        let (data, len, frame_capacity) = match packet {
            [] => (std::ptr::null(), 0, FRAME_SAMPLES),
            packet => (packet.as_ptr(), packet.len() as i32, SAMPLE_RATE as usize / 1000 * 120),
        };
        let mut output = vec![0f32; frame_capacity * self.channels];
        // The output holds frame_capacity frames of every channel.
        let frames = check(unsafe {
            opus_multistream_decode_float(
                self.decoder.as_ptr(),
                data,
                len,
                output.as_mut_ptr(),
                frame_capacity as i32,
                0,
            )
        })?;
        output.truncate(frames as usize * self.channels);
        Ok(output)
    }
}

impl Drop for MultistreamDecoder {
    fn drop(&mut self) {
        // The decoder came from libopus and is destroyed once.
        unsafe { opus_multistream_decoder_destroy(self.decoder.as_ptr()) };
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// One second of a different tone on each channel, and a bass tone on
    /// the last one, which carries LFE in surround layouts.
    fn tones(channels: usize) -> Vec<f32> {
        (0..SAMPLE_RATE as usize)
            .flat_map(|sample| {
                (0..channels).map(move |channel| {
                    let frequency = if channel == channels - 1 { 60.0 } else { 200.0 + 150.0 * channel as f32 };
                    (sample as f32 * frequency * std::f32::consts::TAU / SAMPLE_RATE as f32).sin() * 0.4
                })
            })
            .collect()
    }

    fn energy(samples: &[f32], channels: usize, channel: usize) -> f32 {
        samples.chunks_exact(channels).map(|frame| frame[channel] * frame[channel]).sum()
    }

    #[test]
    fn surround_round_trips_every_channel() {
        for channels in [6u8, 8] {
            let mut encoder = SurroundEncoder::new(channels, 448).unwrap();
            let layout = encoder.layout().clone();
            assert_eq!(layout.mapping.len(), channels as usize);
            let packets = encoder.push(&tones(channels as usize)).unwrap();
            assert_eq!(packets.len(), 100);
            let mut decoder = MultistreamDecoder::new(&layout).unwrap();
            let decoded: Vec<f32> = packets.iter().flat_map(|packet| decoder.decode(packet).unwrap()).collect();
            assert_eq!(decoded.len(), SAMPLE_RATE as usize * channels as usize);
            for channel in 0..channels as usize {
                assert!(
                    energy(&decoded, channels as usize, channel) > 100.0,
                    "channel {channel} of {channels} is silent"
                );
            }
        }
    }

    #[test]
    fn the_stereo_layout_decodes_plain_opus_and_conceals_losses() {
        let mut encoder = crate::OpusEncoder::new(2, 128).unwrap();
        let packets = encoder.push(&tones(2)).unwrap();
        let mut decoder = MultistreamDecoder::new(&MultistreamLayout::stereo()).unwrap();
        assert_eq!(decoder.decode(&packets[0]).unwrap().len(), FRAME_SAMPLES * 2);
        assert_eq!(decoder.decode(&[]).unwrap().len(), FRAME_SAMPLES * 2);
    }

    #[test]
    fn a_mapping_of_the_wrong_length_fails() {
        let layout = MultistreamLayout { channels: 6, streams: 4, coupled_streams: 2, mapping: vec![0, 1] };
        assert!(MultistreamDecoder::new(&layout).is_err());
    }
}
