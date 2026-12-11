// SPDX-License-Identifier: MPL-2.0

use arc_proto::v1::{Codec, CodecCapability};

/// Codecs in the host's order of preference. AV1 gives the same quality at
/// a lower bitrate than HEVC, HEVC at a lower bitrate than H.264, and H.264
/// decodes everywhere. Clients offer AV1 only where hardware decodes it.
const PREFERENCE: [Codec; 3] = [Codec::Av1, Codec::Hevc, Codec::H264];

/// Picks the codec and color format for a display from the intersection of
/// host encoders and client decoders. The color formats follow the client's
/// order, because the client offers the format its user chose first, and the
/// codecs within one format start with the client's preferred codec and
/// follow the host's preference after it. Returns the host encoder's
/// capability.
pub fn choose(
    host_encoders: &[CodecCapability],
    client_decoders: &[CodecCapability],
    preferred: Option<Codec>,
    width: u32,
    height: u32,
) -> Option<CodecCapability> {
    let fits =
        |capability: &CodecCapability| within(capability.max_width, width) && within(capability.max_height, height);
    let mut formats = Vec::new();
    for decoder in client_decoders.iter().filter(|decoder| fits(decoder)) {
        if !formats.contains(&(decoder.chroma, decoder.bit_depth)) {
            formats.push((decoder.chroma, decoder.bit_depth));
        }
    }
    formats.into_iter().find_map(|(chroma, bit_depth)| {
        preferred.into_iter().chain(PREFERENCE).find_map(|codec| {
            let matches = |capability: &&CodecCapability| {
                capability.codec == codec as i32
                    && capability.chroma == chroma
                    && capability.bit_depth == bit_depth
                    && fits(capability)
            };
            client_decoders.iter().find(matches)?;
            host_encoders.iter().find(matches).cloned()
        })
    })
}

/// A maximum of 0 means the side reported no limit.
fn within(max: u32, value: u32) -> bool {
    max == 0 || value <= max
}

#[cfg(test)]
mod tests {
    use arc_proto::v1::ChromaFormat;

    use super::*;

    fn capability(codec: Codec, chroma: ChromaFormat, bit_depth: u32) -> CodecCapability {
        CodecCapability { codec: codec as i32, chroma: chroma as i32, bit_depth, ..Default::default() }
    }

    #[test]
    fn the_clients_format_comes_before_the_hosts_codec_preference() {
        let host = [
            capability(Codec::Av1, ChromaFormat::ChromaFormat420, 8),
            capability(Codec::Hevc, ChromaFormat::ChromaFormat420, 8),
            capability(Codec::Hevc, ChromaFormat::ChromaFormat444, 8),
        ];
        let client = [
            capability(Codec::Hevc, ChromaFormat::ChromaFormat444, 8),
            capability(Codec::Av1, ChromaFormat::ChromaFormat420, 8),
            capability(Codec::Hevc, ChromaFormat::ChromaFormat420, 8),
        ];
        let chosen = choose(&host, &client, None, 1920, 1080).unwrap();
        assert_eq!((chosen.codec, chosen.chroma), (Codec::Hevc as i32, ChromaFormat::ChromaFormat444 as i32));
    }

    #[test]
    fn the_preferred_codec_comes_first_within_a_format() {
        let host = [
            capability(Codec::Av1, ChromaFormat::ChromaFormat420, 8),
            capability(Codec::H264, ChromaFormat::ChromaFormat420, 8),
        ];
        let client = [
            capability(Codec::Av1, ChromaFormat::ChromaFormat420, 8),
            capability(Codec::Hevc, ChromaFormat::ChromaFormat420, 8),
            capability(Codec::H264, ChromaFormat::ChromaFormat420, 8),
        ];
        assert_eq!(choose(&host, &client, Some(Codec::H264), 1920, 1080).unwrap().codec, Codec::H264 as i32);
        assert_eq!(choose(&host, &client, Some(Codec::Hevc), 1920, 1080).unwrap().codec, Codec::Av1 as i32);
    }

    #[test]
    fn a_host_without_the_format_streams_the_next_one() {
        let host = [
            capability(Codec::Hevc, ChromaFormat::ChromaFormat420, 8),
            capability(Codec::H264, ChromaFormat::ChromaFormat420, 8),
        ];
        let client = [
            capability(Codec::Hevc, ChromaFormat::ChromaFormat444, 10),
            capability(Codec::H264, ChromaFormat::ChromaFormat420, 8),
            capability(Codec::Hevc, ChromaFormat::ChromaFormat420, 8),
        ];
        let chosen = choose(&host, &client, None, 1920, 1080).unwrap();
        assert_eq!((chosen.codec, chosen.bit_depth), (Codec::Hevc as i32, 8));
    }

    #[test]
    fn displays_beyond_the_limit_skip_the_codec() {
        let mut av1 = capability(Codec::Av1, ChromaFormat::ChromaFormat420, 8);
        av1.max_width = 4096;
        let host = [av1, capability(Codec::H264, ChromaFormat::ChromaFormat420, 8)];
        let client = [
            capability(Codec::Av1, ChromaFormat::ChromaFormat420, 8),
            capability(Codec::H264, ChromaFormat::ChromaFormat420, 8),
        ];
        assert_eq!(choose(&host, &client, None, 5120, 1440).unwrap().codec, Codec::H264 as i32);
    }
}
