// SPDX-License-Identifier: MPL-2.0
#include "feedback.hpp"
namespace arc::rtp {
void ArrivalLog::add(uint16_t id, Time time) {
    int64_t seq = highest ? unwrap(id, *highest) : id;
    if (!highest || seq > *highest)
        highest = seq;
    if (seq <= *highest - 10000 || reported.contains(seq))
        return;
    arrivals.erase(arrivals.begin(), arrivals.upper_bound(*highest - 10000));
    if (!reported.empty() && seq < reported.rbegin()->first) {
        if (reported.size() >= 100 && seq < reported.begin()->first)
            return;
        auto after = reported.upper_bound(seq);
        arrivals.insert(after, reported.end());
        reported.erase(after, reported.end());
    }
    arrivals.try_emplace(
        seq, std::chrono::duration_cast<std::chrono::microseconds>(time.time_since_epoch()).count() / 250);
}
binary ArrivalLog::report(uint32_t source) {
    if (arrivals.empty())
        return {};
    auto base = arrivals.begin()->first;
    auto end = std::min(base + 256, arrivals.rbegin()->first + 1);
    auto reference = arrivals.begin()->second / 256;
    int64_t prior = reference * 256;
    std::vector<unsigned> symbols;
    binary deltas;
    for (auto seq = base; seq < end; seq++) {
        auto item = arrivals.find(seq);
        if (item == arrivals.end()) {
            symbols.push_back(0);
            continue;
        }
        auto d = item->second - prior;
        if (d < -32768 || d > 32767)
            break;
        bool small = d >= 0 && d <= 255;
        symbols.push_back(small ? 1 : 2);
        if (!small)
            deltas.push_back(byte(uint16_t(d) >> 8));
        deltas.push_back(byte(d));
        prior = item->second;
        reported.insert(arrivals.extract(item));
        if (reported.size() > 100)
            reported.erase(reported.begin());
    }
    size_t n = symbols.size(), chunks = (n + 6) / 7;
    auto b = feedback(15, 205, source, (20 + 2 * chunks + deltas.size() + 3) & ~size_t(3));
    put16(b, 12, base);
    put16(b, 14, n);
    put32(b, 16, (uint32_t(reference) << 8) | count++);
    for (size_t j = 0; j < chunks; j++) {
        unsigned chunk = 0xc000;
        for (size_t k = 0; k < 7 && 7 * j + k < n; k++)
            chunk |= symbols[7 * j + k] << (12 - 2 * k);
        put16(b, 20 + 2 * j, chunk);
    }
    std::copy(deltas.begin(), deltas.end(), b.begin() + 20 + 2 * chunks);
    return b;
}
std::vector<Sample> decode_twcc(Bytes p) {
    p = rtcp_content(p);
    if (p.size() < 20 || rtcp_kind(p) != 0x8fcd)
        return {};
    size_t count = get16(p, 14);
    if (count > 10000)
        return {};
    std::vector<unsigned> status;
    size_t pos = 20;
    while (status.size() < count) {
        if (pos + 2 > p.size())
            return {};
        auto chunk = get16(p, pos);
        pos += 2;
        if (!(chunk & 0x8000)) {
            auto n = chunk & 8191;
            if (!n || n > count - status.size())
                return {};
            status.insert(status.end(), n, (chunk >> 13) & 3);
        } else {
            int bits = (chunk & 0x4000) ? 2 : 1;
            for (int shift = 14 - bits; shift >= 0 && status.size() < count; shift -= bits)
                status.push_back((chunk >> shift) & ((1 << bits) - 1));
        }
    }
    int64_t ticks = get32(p, 16) & 0xffffff00u;
    std::vector<Sample> out;
    for (auto type : status) {
        Sample item{uint16_t(get16(p, 12) + out.size()), {}};
        if (type == 3 || pos + type > p.size())
            return {};
        if (type) {
            ticks += type == 1 ? int(unsigned(p[pos])) : int(int16_t(get16(p, pos)));
            item.received_ticks = ticks;
            pos += type;
        }
        out.push_back(item);
    }
    return out;
}
void Feedback::round_trip(std::chrono::milliseconds rtt, Time now) {
    screen.round_trip(rtt.count(), ms(now));
    kbps = unsigned(screen.estimate() / 1000);
}
void Feedback::desired(double bps) {
    screen.desired(bps);
    kbps = unsigned(screen.estimate() / 1000);
}
uint64_t Feedback::sent(Time now, size_t size) {
    if (history.size() == 10000)
        history.pop_front();
    history.push_back({serial++, now, size});
    screen.sent(size, ms(now));
    return serial - 1;
}
static Clock::duration milliseconds(double value) {
    return std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(value));
}
Clock::duration Feedback::queueing() const {
    return milliseconds(screen.queueing());
}
Time Feedback::overdue() const {
    if (uncovered == serial)
        return Time::max();
    const auto oldest = history.size() - std::min<uint64_t>(serial - uncovered, history.size());
    return milliseconds(screen.least_round_trip()) +
           std::max(history[oldest].sent + 500ms, progress_at + 100ms);
}
Feedback::Fate Feedback::fate(uint64_t id) const {
    const auto age = serial - 1 - id; // Wraps for a packet that never left.
    if (age >= history.size())
        return Fate::Lost;
    const auto &record = history[history.size() - 1 - age];
    return record.acked ? Fate::Arrived : record.missing ? Fate::Lost : Fate::Unknown;
}
void Feedback::update(Bytes packet, Time now) {
    if (history.empty())
        return;
    std::vector<Delivery> changes;
    for (auto s : decode_twcc(packet)) {
        auto n = uint16_t(history.back().id - s.sequence);
        if (n >= history.size())
            continue;
        auto &rec = history[history.size() - 1 - n];
        if (rec.id >= uncovered) {
            uncovered = rec.id + 1;
            progress_at = now;
        }
        if (rec.acked)
            continue;
        Delivery d{rec.id, ms(rec.sent), rec.size, {}};
        if (s.received_ticks) {
            rec.acked = true;
            // The 24-bit reference time wraps every 2^32 quarter milliseconds.
            int64_t ticks = *s.received_ticks;
            if (newest)
                ticks = *newest + int32_t(uint32_t(ticks) - uint32_t(*newest));
            if (!newest || ticks > *newest)
                newest = ticks;
            d.arrival_ms = ticks * .25;
        } else if (!rec.missing)
            rec.missing = true;
        else
            continue;
        changes.push_back(d);
    }
    if (changes.empty())
        return;
    screen.update(changes, ms(now));
    kbps = unsigned(screen.estimate() / 1000);
    loss = screen.loss_rate();
}
} // namespace arc::rtp
