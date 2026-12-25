// SPDX-License-Identifier: MPL-2.0
#include "reports.hpp"
#include <cmath>

namespace arc::rtp {
static int64_t video_ticks(Clock::duration d) {
    return std::chrono::duration_cast<std::chrono::duration<int64_t, std::ratio<1, 90000>>>(d).count();
}
void Reports::sent(uint32_t timestamp, size_t size, Time now) {
    ++sent_packets;
    sent_bytes += size;
    last_send = now;
    last_timestamp = timestamp;
}
void Reports::arrival(uint16_t sequence, uint32_t timestamp, Time now) {
    if (!highest)
        first = sequence;
    highest = highest ? std::max(*highest, unwrap(sequence, *highest)) : int64_t(sequence);
    ++received;
    auto transit = video_ticks(now.time_since_epoch()) - timestamp;
    if (previous_transit) {
        auto delta = int32_t(uint32_t(transit - *previous_transit));
        jitter += (std::abs(double(delta)) - jitter) / 16;
    }
    previous_transit = transit;
}
void Reports::stamp(binary &packet, size_t offset, Time now) {
    auto since = std::chrono::system_clock::now().time_since_epoch();
    auto seconds = std::chrono::duration_cast<std::chrono::seconds>(since);
    put32(packet, offset, seconds.count() + 2208988800ULL);
    put32(packet, offset + 4, uint32_t(std::chrono::duration<double>(since - seconds).count() * 4294967296.));
    if (pending.size() == 16)
        pending.pop_front();
    pending.push_back({get32(packet, offset + 2), now});
}
void Reports::sample(uint32_t token, uint32_t delay, Time now) {
    auto item = std::ranges::find(pending, token, &Pending::token);
    if (item == pending.end())
        return;
    auto elapsed = now - item->sent - std::chrono::duration<double>(double(delay) / 65536);
    if (elapsed >= 0s && elapsed <= 10s) {
        rtt = std::max(1ms, std::chrono::ceil<std::chrono::milliseconds>(elapsed));
        pending.erase(pending.begin(), std::next(item));
    }
}
binary Reports::sender_report(Time now) {
    if (!sent_packets)
        return {};
    auto b = feedback(0, 200, 0, 28);
    put32(b, 4, local);
    stamp(b, 8, now);
    put32(b, 16, last_timestamp + video_ticks(now - last_send));
    put32(b, 20, sent_packets);
    put32(b, 24, sent_bytes);
    return b;
}
binary Reports::empty_report() const {
    binary b(8);
    b[0] = byte{0x80};
    b[1] = byte{201};
    put16(b, 2, 1);
    put32(b, 4, local);
    return b;
}
Time Reports::keep_awake(Time now, Time quiet_since) {
    constexpr auto silence = 20ms;
    const auto next = std::max(quiet_since, last_report) + silence;
    if (now < next)
        return next;
    empty_due = true;
    return now + silence;
}
binary Reports::receiver_reference(Time now) {
    auto b = feedback(0, 207, 0, 20);
    put32(b, 4, local);
    b[8] = byte{4};
    put16(b, 10, 2);
    stamp(b, 12, now);
    return b;
}
void Reports::refresh_reference(binary &packet, Time now) {
    auto token = get32(packet, 14);
    std::erase_if(pending, [token](auto &entry) { return entry.token == token; });
    stamp(packet, 12, now);
}

binary Reports::process(Bytes p, Time now, uint32_t primary) {
    p = rtcp_content(p);
    if (p.size() < 8 || p.size() % 4)
        return {};
    auto type = unsigned(p[1]);
    if (type == 200 && p.size() >= 28 && get32(p, 4) == primary && highest) {
        auto b = feedback(1, 201, primary, 32);
        put32(b, 4, local);
        auto expected = *highest - first + 1;
        auto interval = expected - prior_expected;
        auto lost = interval - (received - prior_received);
        auto fraction = interval > 0 && lost > 0 ? std::min<int64_t>(255, 256 * lost / interval) : 0;
        prior_received = received;
        prior_expected = expected;
        put32(b, 12,
              (fraction << 24) | (std::clamp<int64_t>(expected - received, -8388608, 8388607) & 0xffffff));
        put32(b, 16, *highest);
        put32(b, 20, uint32_t(jitter));
        put32(b, 24, get32(p, 10));
        return b;
    }
    if (type == 201) {
        for (unsigned i = 0; i < (unsigned(p[0]) & 31); i++) {
            size_t pos = 8 + 24 * i;
            if (pos + 24 > p.size())
                break;
            if (get32(p, pos) == local)
                sample(get32(p, pos + 16), get32(p, pos + 20), now);
        }
    }
    if (type != 207)
        return {};
    for (size_t pos = 8; pos + 4 <= p.size();) {
        auto end = pos + 4 + 4 * get16(p, pos + 2);
        if (end > p.size())
            return {};
        if (p[pos] == byte{4} && end - pos == 12) {
            auto b = feedback(0, 207, 0, 24);
            put32(b, 4, local);
            b[8] = byte{5};
            put16(b, 10, 3);
            put32(b, 12, get32(p, 4));
            put32(b, 16, get32(p, pos + 6));
            return b;
        }
        if (p[pos] == byte{5} && get32(p, 4) == primary)
            for (size_t i = pos + 4; i + 12 <= end; i += 12)
                if (get32(p, i) == local)
                    sample(get32(p, i + 4), get32(p, i + 8), now);
        pos = end;
    }
    return {};
}
bool Reports::handle_feedback(Bytes packet, Time arrival) {
    auto response = process(packet, arrival, local);
    if (response.empty())
        return false;
    reply = std::move(response);
    reference_arrival = arrival;
    return true;
}

} // namespace arc::rtp
