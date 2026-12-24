// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "rtp.hpp"
namespace arc::rtp {
// Each negotiated source has a single peer. A repeated FIR command for
// the same source must not trigger another expensive intra frame.
class KeyframeRequests {
    uint32_t source;
    std::optional<std::pair<uint32_t, uint8_t>> previous;

  public:
    explicit KeyframeRequests(uint32_t ssrc) : source(ssrc) {}
    bool accept(Bytes packet) {
        packet = rtcp_content(packet);
        if (packet.size() < 12)
            return false;
        if (rtcp_kind(packet) == 0x81ce)
            return packet.size() == 12 && get32(packet, 8) == source;
        if (rtcp_kind(packet) != 0x84ce || (packet.size() - 12) % 8)
            return false;
        // FIR targets are the SSRCs in its feedback entries.
        for (size_t offset = 12; offset < packet.size(); offset += 8) {
            if (get32(packet, offset) != source)
                continue;
            auto current = std::pair{get32(packet, 4), uint8_t(packet[offset + 4])};
            if (previous == current)
                return false;
            previous = current;
            return true;
        }
        return false;
    }
};
} // namespace arc::rtp
