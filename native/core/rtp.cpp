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
void History::remember(binary p, uint64_t copy) {
    if (originals.size() == 4000)
        originals.pop_front();
    originals.push_back({std::move(p), copy, {}});
    ++count;
}
std::optional<uint64_t> History::position(uint16_t sequence) const {
    if (originals.empty())
        return {};
    const auto distance = uint16_t(get16(originals.back().packet, 2) - sequence);
    if (distance >= 32768 || distance >= count)
        return {};
    return count - 1 - distance;
}
History::Original *History::find(uint64_t position) {
    const auto distance = count - 1 - position;
    return distance < originals.size() ? &originals[originals.size() - 1 - distance] : nullptr;
}
void History::repaired(uint64_t position, uint64_t copy, Time now) {
    auto *original = find(position);
    original->copy = copy;
    original->repaired = now;
    ++repair_seq;
}
binary History::prepare(uint64_t position, uint32_t ssrc, unsigned pt) {
    const auto &p = find(position)->packet;
    const auto sequence = get16(p, 2);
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
int64_t Reorder::picture_begin(int64_t packet) const {
    auto edge = boundaries.lower_bound(packet);
    return edge == boundaries.begin() ? fragments.begin()->first
                                      : fragments.upper_bound(*std::prev(edge))->first;
}
void Reorder::discard(int64_t through) {
    auto end = fragments.upper_bound(through);
    for (auto i = fragments.begin(); i != end; ++i)
        bytes -= i->second.data.size();
    fragments.erase(fragments.begin(), end);
    boundaries.erase(boundaries.begin(), boundaries.upper_bound(through));
    keys.erase(keys.begin(), keys.upper_bound(through));
    if (newest_key && *newest_key <= through)
        newest_key.reset();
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
    if (auto part = key_part(codec, data); part != KeyPart::None) {
        newest_key = std::max(newest_key.value_or(id), id);
        if (part == KeyPart::Start)
            keys.insert(id);
    }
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
    flush(now, rtt);
    request(now, rtt);
}
bool Reorder::skip_to_keyframe() {
    for (auto key : keys) {
        const auto end = boundaries.lower_bound(key);
        if (end == boundaries.end())
            return false;
        const auto begin = picture_begin(key);
        const auto gap = holes.lower_bound(begin);
        if (fragments.at(*end).marker && (gap == holes.end() || gap->first > *end)) {
            discard(begin - 1);
            return true;
        }
    }
    return false;
}
void Reorder::flush(Time now, std::chrono::milliseconds rtt) {
    while (!fragments.empty()) {
        auto first = fragments.begin();
        auto end = boundaries.empty() ? std::prev(fragments.end()) : fragments.find(*boundaries.begin());
        if (closed_timestamp == first->second.timestamp) {
            discard(end->first);
            continue;
        }
        // A picture waits for its missing packets until a later keyframe is
        // complete. The sender leaves a picture without its end when it
        // replaces the rest with a keyframe.
        if (!end->second.marker || (!holes.empty() && holes.begin()->first <= end->first)) {
            if (!skip_to_keyframe())
                return;
            continue;
        }
        auto after = std::next(end);
        std::vector<Bytes> payloads;
        payloads.reserve(size_t(end->first - first->first + 1));
        for (auto i = first; i != after; ++i)
            payloads.emplace_back(i->second.data);
        auto result = assemble(codec, first->second.timestamp, payloads);
        if (!result && !started && now - end->second.arrival < 3 * rtt) {
            wake = std::min(wake, end->second.arrival + 3 * rtt);
            return;
        }
        if (result)
            result->sequence = uint16_t(first->first);
        const bool interrupted = missing_prefix;
        closed_timestamp = first->second.timestamp;
        discard(end->first);
        if (result && (!interrupted || (result->key && result->picture_start)))
            output(std::move(*result));
        else
            lost();
    }
}
std::chrono::milliseconds Reorder::Missing::pause(std::chrono::milliseconds rtt) const {
    const auto quick = rtt + 5ms;
    if (attempts <= 3)
        return quick;
    return std::max(quick, std::min(quick * (1 << std::min(attempts - 3, 7u)), 500ms));
}
void Reorder::request(Time now, std::chrono::milliseconds rtt) {
    auto hole = holes.begin();
    if (newest_key) {
        // Nothing before the newest keyframe is needed any more. The gap
        // right before the part that arrived may hold its beginning.
        auto begin = picture_begin(*newest_key);
        for (hole = holes.lower_bound(begin); hole != holes.begin() && std::prev(hole)->first == begin - 1;
             --hole)
            --begin;
    }
    // A sender keeps its packets for a limited time, and it may not say when it
    // has lost one. Most stalls of a radio end within a second. On a usable path
    // a repair needs a few round trips at most.
    if (hole != holes.end() && hole->second.attempts) {
        const auto limit = hole->second.first + std::max<std::chrono::milliseconds>(1s, 8 * (rtt + 5ms));
        if (now >= limit)
            stuck();
        else
            wake = std::min(wake, limit);
    }
    for (; hole != holes.end(); ++hole) {
        auto &[position, missing] = *hole;
        if (!missing.attempts || now - missing.last >= missing.pause(rtt)) {
            nack(uint16_t(position));
            if (!missing.attempts++)
                missing.first = now;
            missing.last = now;
        }
        wake = std::min(wake, missing.last + missing.pause(rtt));
    }
}
} // namespace arc::rtp
