// SPDX-License-Identifier: MPL-2.0
#include "annex_b.hpp"
#include <cstring>

namespace arc::rtp {
namespace {
struct Prefix {
    size_t start, after;
};
Prefix next_prefix(Bytes data) {
    // Search in bulk for 00 00 01, including the optional preceding zero.
    // The final byte of an escaped 00 00 03 01 is never a delimiter.
    size_t i = 2;
    while (i < data.size()) {
        auto one = static_cast<const byte *>(std::memchr(data.data() + i, 1, data.size() - i));
        if (!one)
            break;
        size_t at = size_t(one - data.data());
        if (one[-1] == byte{} && one[-2] == byte{}) {
            size_t length = at >= 3 && one[-3] == byte{} ? 4 : 3;
            return {at + 1 - length, at + 1};
        }
        i = at + 1;
    }
    return {data.size(), data.size()};
}
size_t ceil_div(size_t size, size_t divisor) {
    return size / divisor + (size % divisor != 0);
}
size_t fragment_size(size_t size, size_t header) {
    auto count = ceil_div(size, video_payload_limit);
    return ceil_div(size, count) - header - 1;
}
} // namespace

size_t nal_packets(bool hevc, size_t size) {
    if (size <= video_payload_limit)
        return 1;
    const size_t header = hevc ? 2 : 1;
    return ceil_div(size - header, fragment_size(size, header));
}

std::vector<binary> packetize_annex_b(VideoCodec codec, Bytes data, uint32_t ssrc, unsigned pt,
                                      uint16_t sequence, uint32_t timestamp, size_t capacity) {
    auto prefix = next_prefix(data);
    if ((codec != VideoCodec::H264 && codec != VideoCodec::HEVC) || pt > 127 || prefix.after == data.size() ||
        !std::ranges::all_of(data.first(prefix.start), [](byte b) { return b == byte{}; }))
        throw std::invalid_argument("expected Annex B video");
    const bool hevc = codec == VideoCodec::HEVC;
    const size_t header = hevc ? 2 : 1;
    const size_t fu = header + 1;
    std::vector<binary> packets;
    packets.reserve(std::min(capacity, ceil_div(data.size(), video_payload_limit - fu) + 1));
    auto packet = [&](size_t bytes) -> binary & {
        if (packets.size() == capacity)
            throw std::length_error("frame exceeds available pacer capacity");
        auto &out = packets.emplace_back();
        // Leave capacity for TWCC, which is assigned in actual send order.
        out.reserve(20 + bytes);
        out.resize(12 + bytes);
        out[0] = byte{0x80};
        out[1] = byte(pt);
        put16(out, 2, sequence++);
        put32(out, 4, timestamp);
        put32(out, 8, ssrc);
        return out;
    };
    do {
        data = data.subspan(prefix.after);
        prefix = next_prefix(data);
        auto unit = data.first(prefix.start);
        if (unit.size() < header || (unsigned(unit[0]) & 128))
            throw std::invalid_argument("invalid NAL header");
        auto type = hevc ? (unsigned(unit[0]) >> 1) & 63 : unsigned(unit[0]) & 31;
        if (unit.size() == header && !empty_nal_allowed(hevc, type))
            throw std::invalid_argument("missing NAL body");
        if (hevc ? type >= 48 || !(unsigned(unit[1]) & 7) : type == 0 || type >= 24)
            throw std::invalid_argument("unexpected NAL type or temporal ID");
        if (unit.size() <= video_payload_limit) {
            auto &out = packet(unit.size());
            std::memcpy(out.data() + 12, unit.data(), unit.size());
            continue;
        }
        // Keep the balanced fragment sizes used by the transport library.
        const auto chunk = fragment_size(unit.size(), header);
        auto body = unit.subspan(header);
        for (size_t offset = 0; offset < body.size(); offset += chunk) {
            const size_t bytes = std::min(chunk, body.size() - offset);
            auto &out = packet(fu + bytes);
            if (hevc) {
                out[12] = (unit[0] & byte{0x81}) | byte{49 << 1};
                out[13] = unit[1];
            } else
                out[12] = (unit[0] & byte{0xe0}) | byte{28};
            out[12 + header] =
                byte(type | (offset == 0 ? 128 : 0) | (offset + bytes == body.size() ? 64 : 0));
            std::memcpy(out.data() + 12 + fu, body.data() + offset, bytes);
        }
    } while (prefix.start != data.size());
    packets.back()[1] |= byte{0x80};
    return packets;
}
} // namespace arc::rtp
