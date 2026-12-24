// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "rtp.hpp"

namespace arc::rtp {
// End-of-sequence and end-of-stream are the only header-only NAL units.
inline bool empty_nal_allowed(bool hevc, unsigned type) {
    return hevc ? type == 36 || type == 37 : type == 10 || type == 11;
}

// Accept either Annex B start code. Sequence numbers are committed
// only after every NAL has been checked and the packet batch fits.
inline constexpr size_t video_payload_limit = 1120;
// Size includes the NAL header and excludes the start code.
size_t nal_packets(bool hevc, size_t size);
std::vector<binary> packetize_annex_b(VideoCodec codec, Bytes data, uint32_t ssrc, unsigned pt,
                                      uint16_t sequence, uint32_t timestamp, size_t capacity);
} // namespace arc::rtp
