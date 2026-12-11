// SPDX-License-Identifier: MPL-2.0

use arc_proto::v1::{Codec, CodecCapability};

/// Codecs in the host's order of preference. AV1 gives the same quality at
/// a lower bitrate than HEVC, HEVC at a lower bitrate than H.264, and H.264
/// decodes everywhere. Clients offer AV1 only where hardware decodes it.
const PREFERENCE: [Codec; 3] = [Codec::Av1, Codec::Hevc, Codec::H264];

/// Picks the codec for a display from the intersection of host encoders and
/// client decoders. Returns the host encoder's capability.
pub fn choose(
    host_encoders: &[CodecCapability],
    client_decoders: &[CodecCapability],
    width: u32,
    height: u32,
) -> Option<CodecCapability> {
    PREFERENCE.iter().find_map(|&codec| {
        let fits = |capability: &&CodecCapability| {
            capability.codec == codec as i32
                && within(capability.max_width, width)
                && within(capability.max_height, height)
        };
        client_decoders.iter().find(fits)?;
        host_encoders.iter().find(fits).cloned()
    })
}

/// A maximum of 0 means the side reported no limit.
fn within(max: u32, value: u32) -> bool {
    max == 0 || value <= max
}
