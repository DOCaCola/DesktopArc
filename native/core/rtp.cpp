// SPDX-License-Identifier: MPL-2.0
#include "rtp.hpp"
namespace arc::rtp {
std::optional<Packet> Packet::parse(Bytes data) {
    if (data.size() < 12 || (unsigned(data[0]) >> 6) != 2)
        return {};
    size_t pos = 12 + 4 * (unsigned(data[0]) & 15);
    if (pos > data.size())
        return {};
    Packet p{uint16_t(get16(data, 2)),
             get32(data, 4),
             get32(data, 8),
             unsigned(data[1]) & 127,
             bool(unsigned(data[1]) & 128),
             {},
             {}};
    if ((unsigned(data[0]) & 16) != 0) {
        if (pos + 4 > data.size())
            return {};
        auto profile = get16(data, pos);
        auto end = pos + 4 + 4 * get16(data, pos + 2);
        if (end > data.size())
            return {};
        pos += 4;
        if (profile == 0xbede)
            while (pos < end) {
                unsigned tag = unsigned(data[pos++]);
                if (!tag)
                    continue;
                if ((tag >> 4) == 15)
                    break;
                unsigned n = (tag & 15) + 1;
                if (pos + n > end)
                    return {};
                if (tag == 0x31)
                    p.twcc = get16(data, pos);
                pos += n;
            }
        pos = end;
    }
    if ((unsigned(data[0]) & 32) != 0) {
        auto pad = unsigned(data.back());
        if (!pad || pad > data.size() - pos)
            return {};
        data = data.first(data.size() - pad);
    }
    p.payload = data.subspan(pos);
    return p;
}
Bytes rtcp_content(Bytes packet) {
    if (packet.size() < 4 || (unsigned(packet[0]) >> 6) != 2 || (1 + get16(packet, 2)) * 4 != packet.size())
        return {};
    if ((unsigned(packet[0]) & 32) == 0)
        return packet;
    auto padding = unsigned(packet.back());
    if (!padding || padding > packet.size() - 4)
        return {};
    return packet.first(packet.size() - padding);
}
binary feedback(unsigned fmt, unsigned type, uint32_t source, size_t size) {
    binary data(size);
    data[0] = byte(0x80 | fmt);
    data[1] = byte(type);
    put16(data, 2, size / 4 - 1);
    put32(data, 4, 999);
    put32(data, 8, source);
    return data;
}
void History::remember(binary p) {
    if (originals.size() == 4000)
        originals.pop_front();
    originals.push_back({std::move(p), {}});
}
History::Original *History::find(uint16_t sequence) {
    if (originals.empty())
        return nullptr;
    auto distance = uint16_t(get16(originals.back().packet, 2) - sequence);
    if (distance >= originals.size())
        return nullptr;
    auto &original = originals[originals.size() - 1 - distance];
    return get16(original.packet, 2) == sequence ? &original : nullptr;
}
std::optional<size_t> History::repair_size(uint16_t sequence, Time now, std::chrono::milliseconds rtt) {
    auto *original = find(sequence);
    if (!original || (original->last_repair && now - *original->last_repair < rtt))
        return {};
    return Packet::parse(original->packet).value().payload.size();
}
binary History::release(uint16_t sequence, uint32_t ssrc, unsigned pt, Time now) {
    auto wire = prepare(sequence, ssrc, pt);
    accepted(sequence, now);
    return wire;
}
void History::accepted(uint16_t sequence, Time now) {
    find(sequence)->last_repair = now;
    ++repair_seq;
}
binary History::prepare(uint16_t sequence, uint32_t ssrc, unsigned pt) {
    const auto &p = find(sequence)->packet;
    auto packet = Packet::parse(p).value();
    binary out;
    out.reserve(14 + packet.payload.size() + 8); // Leave room for TWCC at release.
    out.insert(out.end(), p.begin(), p.begin() + 12);
    out[0] = byte(0x80);
    out[1] = byte((packet.marker ? 128 : 0) | pt);
    put16(out, 2, repair_seq);
    put32(out, 8, ssrc);
    out.push_back(byte(sequence >> 8));
    out.push_back(byte(sequence));
    out.insert(out.end(), packet.payload.begin(), packet.payload.end());
    return out;
}
void Reorder::discard(int64_t through) {
    auto end = fragments.upper_bound(through);
    for (auto i = fragments.begin(); i != end; ++i)
        bytes -= i->second.data.size();
    fragments.erase(fragments.begin(), end);
    boundaries.erase(boundaries.begin(), boundaries.upper_bound(through));
    // A gap after an unmarked tail may also contain the first slice of
    // the following timestamp. Preserve that ambiguity across the discard.
    auto remaining = holes.upper_bound(through);
    missing_prefix = remaining != holes.begin() && std::prev(remaining)->first == through;
    holes.erase(holes.begin(), remaining);
    next = through + 1;
    started = true;
}
void Reorder::insert(uint16_t seq, uint32_t timestamp, bool marker, Bytes data, Time now) {
    if (data.empty() || data.size() > 65535)
        return;
    auto id = next ? unwrap(seq, highest) : int64_t(seq);
    if (!next) {
        next = id;
        highest = id;
    }
    if (id < *next) {
        if (started || *next - id > 100 || highest - id >= 4000)
            return;
        for (auto i = id + 1; i < *next; i++)
            holes.try_emplace(i);
        next = id;
    }
    if (fragments.contains(id))
        return;
    if (id - *next >= 4000 || bytes + data.size() > 8 * 1024 * 1024) {
        closed_timestamp = timestamp;
        discard(std::max(id, highest) - 1);
        lost();
        if (id < *next)
            return;
        highest = id;
    }
    for (auto i = highest + 1; i < id; i++)
        holes.try_emplace(i);
    highest = std::max(highest, id);
    holes.erase(id);
    bytes += data.size();
    auto packet = fragments.emplace_hint(fragments.end(), id,
                                         Fragment{timestamp, marker, binary(data.begin(), data.end()), now});
    // Only the two edges touching the inserted packet can change. Keeping
    // them here avoids scanning a growing frame on every receiver wake.
    auto after = std::next(packet);
    if (marker || (after != fragments.end() && after->second.timestamp != timestamp))
        boundaries.insert(id);
    if (packet != fragments.begin()) {
        auto prior = std::prev(packet);
        if (prior->second.timestamp != timestamp)
            boundaries.insert(prior->first);
        else if (!prior->second.marker && after != fragments.end())
            boundaries.erase(prior->first);
    }
}
void Reorder::poll(Time now, std::chrono::milliseconds rtt) {
    wake = Time::max();
    for (auto &[seq, hole] : holes) {
        if (hole.attempts < 5 && (!hole.attempts || now - hole.last >= rtt + 5ms)) {
            nack(uint16_t(seq));
            hole.attempts++;
            hole.last = now;
        }
        if (hole.attempts < 5)
            wake = std::min(wake, hole.last + rtt + 5ms);
    }
    flush(now, rtt);
}
std::optional<Time> Reorder::following_frame(int64_t through) const {
    // A later marker with no internal sequence gaps gives us a candidate
    // to advance to. Time its grace period from the first packet received.
    for (auto edge = boundaries.upper_bound(through); edge != boundaries.end(); ++edge) {
        auto first = fragments.upper_bound(through);
        auto last = fragments.find(*edge);
        through = *edge;
        if (!last->second.marker)
            continue;
        auto gap = holes.lower_bound(first->first);
        if (gap != holes.end() && gap->first <= through)
            continue;
        return std::min_element(first, std::next(last), [](const auto &a, const auto &b) {
            return a.second.arrival < b.second.arrival;
        })->second.arrival;
    }
    return {};
}
void Reorder::flush(Time now, std::chrono::milliseconds rtt) {
    while (!fragments.empty()) {
        auto first = fragments.begin();
        auto end = boundaries.empty() ? std::prev(fragments.end()) : fragments.find(*boundaries.begin());
        if (closed_timestamp == first->second.timestamp) {
            discard(end->first);
            continue;
        }
        auto after = std::next(end);
        // Until another timestamp arrives there is no evidence that the
        // last train of an unmarked frame has finished. The queue's packet
        // and byte bounds still apply during a stall.
        if (!end->second.marker && after == fragments.end())
            return;
        // A missing tail may be in the gap before the next timestamp.
        auto through = end->second.marker ? end->first : after->first - 1;
        bool missing = !holes.empty() && holes.begin()->first <= through;
        for (auto i = holes.begin(); i != holes.end() && i->first <= through; ++i)
            if (i->second.attempts < 5)
                return;
            else if (now - i->second.last < 3 * rtt) {
                wake = std::min(wake, i->second.last + 3 * rtt);
                return;
            }
        if (!end->second.marker && !missing) {
            auto candidate = following_frame(end->first);
            if (!candidate)
                return;
            if (now - *candidate < 3 * rtt) {
                wake = std::min(wake, *candidate + 3 * rtt);
                return;
            }
        }
        // Distinguish an expired gap *before* this timestamp from loss
        // inside it. A complete keyframe can recover the stream immediately.
        auto within = holes.lower_bound(first->first);
        if (!end->second.marker || (within != holes.end() && within->first <= end->first)) {
            closed_timestamp = first->second.timestamp;
            discard(through);
            lost();
            continue;
        }
        std::vector<Bytes> payloads;
        payloads.reserve(size_t(end->first - first->first + 1));
        for (auto i = first; i != after; ++i)
            payloads.emplace_back(i->second.data);
        auto result = assemble(codec, first->second.timestamp, payloads);
        if (!result && !started && now - end->second.arrival < 3 * rtt) {
            wake = std::min(wake, end->second.arrival + 3 * rtt);
            return;
        }
        bool interrupted = missing || missing_prefix;
        closed_timestamp = first->second.timestamp;
        discard(end->first);
        if (result && (!interrupted || (result->key && result->picture_start)))
            output(std::move(*result));
        else
            lost();
    }
}
} // namespace arc::rtp
