// SPDX-License-Identifier: MPL-2.0
#include "annex_b.hpp"

namespace arc::rtp {
namespace {
constexpr size_t max_frame_bytes = 8 * 1024 * 1024;
bool nals(Frame &frame, std::span<const Bytes> packets, bool hevc) {
    auto type = [&](byte header) { return hevc ? (unsigned(header) >> 1) & 63 : unsigned(header) & 31; };
    const unsigned aggregate = hevc ? 48 : 24;
    const unsigned fragment = hevc ? 49 : 28;
    const size_t header = hevc ? 2 : 1;
    size_t input_size = 0;
    for (auto packet : packets)
        input_size += packet.size();
    frame.data.reserve(std::min(input_size + 4, max_frame_bytes));
    auto begin_unit = [&](byte first, byte second, Bytes body) {
        auto id = type(first);
        if ((unsigned(first) & 128) || id >= aggregate || (hevc ? !(unsigned(second) & 7) : !id))
            return false;
        if (hevc ? (id >= 16 && id <= 21) : id == 5) {
            frame.key = true;
            // H.264 first_mb_in_slice == 0 has the single-bit Exp-Golomb
            // code 1. HEVC begins with first_slice_segment_in_pic_flag.
            frame.picture_start |= !body.empty() && (unsigned(body.front()) & 0x80);
        }
        frame.data.insert(frame.data.end(), {byte{0}, byte{0}, byte{0}, byte{1}, first});
        if (hevc)
            frame.data.push_back(second);
        return true;
    };
    auto unit = [&](Bytes data) {
        if (data.size() < header ||
            (data.size() == header && !empty_nal_allowed(hevc, type(data[0]))) ||
            !begin_unit(data[0], hevc ? data[1] : byte{}, data.subspan(header)))
            return false;
        frame.data.insert(frame.data.end(), data.begin() + header, data.end());
        return frame.data.size() <= max_frame_bytes;
    };
    // The output belongs to this assembly attempt until all NAL units pass
    // validation. Append fragments in place and discard the frame on failure.
    std::optional<size_t> open;
    for (auto p : packets) {
        if (p.size() < header || (unsigned(p[0]) & 128) || (hevc && !(unsigned(p[1]) & 7)))
            return false;
        auto id = type(p[0]);
        if (id == fragment) {
            if (p.size() <= header + 1)
                return false;
            auto bits = unsigned(p[header]);
            bool start = bits & 128, end = bits & 64;
            if (start == open.has_value() || (start && end) || (!hevc && (bits & 32)))
                return false;
            auto first = byte(hevc ? (unsigned(p[0]) & 0x81) | ((bits & 63) << 1)
                                   : (unsigned(p[0]) & 0xe0) | (bits & 31));
            if (start) {
                if (!begin_unit(first, p[1], p.subspan(header + 1)))
                    return false;
                open = frame.data.size() - header;
            } else if (frame.data[*open] != first || (hevc && frame.data[*open + 1] != p[1]))
                return false;
            frame.data.insert(frame.data.end(), p.begin() + header + 1, p.end());
            if (frame.data.size() > max_frame_bytes)
                return false;
            if (end)
                open.reset();
        } else if (open)
            return false;
        else if (id == aggregate) {
            p = p.subspan(header);
            size_t count = 0;
            while (!p.empty()) {
                if (p.size() < 2)
                    return false;
                size_t size = get16(p, 0);
                p = p.subspan(2);
                if (size > p.size() || !unit(p.first(size)))
                    return false;
                p = p.subspan(size);
                ++count;
            }
            if (!count || (hevc && count < 2))
                return false;
        } else if (!unit(p))
            return false;
    }
    return !open && !frame.data.empty();
}
std::optional<size_t> length(Bytes &data) {
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 56 && !data.empty(); shift += 7) {
        auto b = unsigned(data.front());
        data = data.subspan(1);
        value |= uint64_t(b & 127) << shift;
        if (!(b & 128)) {
            if (value > data.size())
                return {};
            return size_t(value);
        }
    }
    return {};
}
bool append_obu(binary &out, Bytes obu) {
    if (obu.empty())
        return false;
    unsigned first = unsigned(obu.front()), type = (first >> 3) & 15;
    auto header = (first & 4) ? 2u : 1u;
    if ((first & 0x81) || !type || obu.size() < header || (header == 2 && (unsigned(obu[1]) & 7)))
        return false;
    auto data = obu.subspan(header);
    if (first & 2) {
        auto size = length(data);
        if (!size || *size != data.size())
            return false;
    }
    if (type == 2 || type == 8)
        return true; // Delimiter and tile list are absent from decoder input.
    out.push_back(byte(first | 2));
    if (header == 2)
        out.push_back(obu[1]);
    size_t size = data.size();
    do {
        auto b = size & 127;
        size >>= 7;
        out.push_back(byte(b | (size ? 128 : 0)));
    } while (size);
    out.insert(out.end(), data.begin(), data.end());
    return out.size() <= max_frame_bytes;
}
bool av1(Frame &frame, std::span<const Bytes> packets) {
    binary open;
    for (auto p : packets) {
        if (p.size() < 2)
            return false;
        unsigned flags = unsigned(p[0]), count = (flags >> 4) & 3;
        bool continuation = flags & 128, more = flags & 64, sequence = flags & 8;
        if (continuation == open.empty() || (sequence && (continuation || !frame.data.empty())))
            return false;
        frame.key |= sequence;
        frame.picture_start |= sequence;
        p = p.subspan(1);
        unsigned elements = 0;
        while (!p.empty()) {
            ++elements;
            auto bytes = count == elements ? std::optional<size_t>(p.size()) : length(p);
            if (!bytes || !*bytes)
                return false;
            auto element = p.first(*bytes);
            p = p.subspan(*bytes);
            if (!open.empty() || (p.empty() && more)) {
                open.insert(open.end(), element.begin(), element.end());
                if (p.empty() && more)
                    continue;
                if (!append_obu(frame.data, open))
                    return false;
                open.clear();
            } else if (!append_obu(frame.data, element))
                return false;
        }
        if (count && count != elements)
            return false;
    }
    return open.empty() && !frame.data.empty();
}
} // namespace
KeyPart key_part(VideoCodec codec, Bytes payload) {
    if (codec == VideoCodec::AV1)
        return unsigned(payload.front()) & 8 ? KeyPart::Start : KeyPart::None;
    const bool hevc = codec == VideoCodec::HEVC;
    const size_t header = hevc ? 2 : 1;
    auto slice = [&](unsigned type, Bytes body) {
        if (hevc ? type < 16 || type > 21 : type != 5)
            return KeyPart::None;
        return !body.empty() && (unsigned(body.front()) & 128) ? KeyPart::Start : KeyPart::Other;
    };
    auto unit = [&](Bytes data) {
        return data.size() <= header ? KeyPart::None
                                     : slice(hevc ? (unsigned(data[0]) >> 1) & 63 : unsigned(data[0]) & 31,
                                             data.subspan(header));
    };
    if (payload.size() <= header)
        return KeyPart::None;
    const auto type = hevc ? (unsigned(payload[0]) >> 1) & 63 : unsigned(payload[0]) & 31;
    if (type == (hevc ? 49 : 28)) {
        const auto bits = unsigned(payload[header]);
        const auto part = slice(bits & (hevc ? 63 : 31), payload.subspan(header + 1));
        return part == KeyPart::Start && !(bits & 128) ? KeyPart::Other : part;
    }
    if (type != (hevc ? 48 : 24))
        return unit(payload);
    auto part = KeyPart::None;
    for (payload = payload.subspan(header); payload.size() > 2;) {
        const size_t size = std::min(size_t(get16(payload, 0)), payload.size() - 2);
        part = std::max(part, unit(payload.subspan(2, size)));
        payload = payload.subspan(2 + size);
    }
    return part;
}
std::optional<Frame> assemble(VideoCodec codec, uint32_t timestamp, std::span<const Bytes> packets) {
    Frame frame{timestamp, false, {}};
    if (codec == VideoCodec::AV1 ? av1(frame, packets) : nals(frame, packets, codec == VideoCodec::HEVC))
        return frame;
    return {};
}
} // namespace arc::rtp
