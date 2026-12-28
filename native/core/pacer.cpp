// SPDX-License-Identifier: MPL-2.0
#include "pacer.hpp"

namespace arc::rtp {
namespace {
// Timers can wake a few milliseconds late. A train makes up for the lost time
// until it holds this much of the pacing rate. The estimator keeps bursts for
// shallow queues at least this long, so late wakes never extend those.
constexpr double late_train_seconds = .005;
// Media keeps up with a queue served at this multiple of the estimate. Capture
// can spend idle credit all at once, and packet headers add to its bytes. At
// exactly the estimate that backlog would last as long as the motion.
constexpr double service_rate = 1.03;
// The estimator has no receive rate until arrivals span 40 ms. A fast link
// still takes a few milliseconds to deliver a large train, which shortens the
// time until the next one arrives. Limiting large trains to this much of the
// pacing rate lets two waits cover 40 ms. Smaller trains keep their size.
constexpr double large_train_seconds = .022;
constexpr double large_train_bytes = 63000;
// Stands for a packet that never left, which reports cannot cover.
constexpr uint64_t lost_copy = UINT64_MAX;
double train_limit(Pace pace) {
    const auto rate = pace.bps / 8.;
    return std::min({double(pace.burst_bytes), rate * .040,
                     std::max(large_train_bytes, rate * large_train_seconds)});
}
} // namespace
bool Pacer::ready(Time now) const {
    if (empty() || waiting_for_socket())
        return false;
    if (now >= release)
        return true;
    const auto elapsed = std::chrono::duration<double>(now - last).count();
    return debt_bytes - elapsed * prior_bytes_per_second < train_limit(feedback_log.pacing());
}
void Pacer::add(uint32_t primary, uint32_t repair, unsigned repair_pt) {
    if (primary == repair || repair_pt > 127)
        throw std::invalid_argument("invalid repair parameters");
    for (auto &[id, source] : sources)
        if (id == primary || id == repair || source.repair_ssrc == primary || source.repair_ssrc == repair)
            throw std::invalid_argument("duplicate SSRC");
    auto &source = sources[primary];
    source.repair_ssrc = repair;
    source.repair_pt = repair_pt;
}
size_t Pacer::retire(uint32_t primary, Time now) {
    auto dropped = suspend(primary, now);
    sources.erase(primary);
    return dropped;
}
size_t Pacer::suspend(uint32_t primary, Time now) {
    // The pending datagram still owns the queue front until commit. Cancel
    // its socket retry first so discard_waiting also drops that front.
    if (pending && pending->info.primary == primary) {
        pending.reset();
        release = now;
    }
    auto dropped = discard_waiting(primary);
    auto &source = sources.at(primary);
    source.replacing = true;
    source.last_copy.reset();
    if (last_primary == primary) {
        // Keep probing through the most recently sent visible source.
        // The outstanding connection feedback and stall deadline stay intact.
        last_primary.reset();
        std::optional<uint64_t> newest;
        for (auto &[id, other] : sources) {
            if (other.last_copy > newest) {
                last_primary = id;
                newest = other.last_copy;
            }
        }
    }
    media_waiting = waiting_packets > 0;
    return dropped;
}
void Pacer::enqueue(binary packet) {
    // Extensions are assigned at release. The input is a packetizer output.
    if (packet.size() <= 12 || packet[0] != byte{0x80} || !sources.contains(get32(packet, 8)))
        throw std::invalid_argument("expected registered primary RTP with a fixed header");
    if (!available_packets())
        throw std::length_error("pacer capacity exceeded");
    auto &source = sources.at(get32(packet, 8));
    if (!source.sequence)
        source.sequence = uint16_t(get16(packet, 2));
    source.waiting_bytes += packet.size() - 12;
    queued_payload += packet.size() - 12;
    source.waiting.push_back(std::move(packet));
    ++waiting_packets;
}
std::optional<Pacer::Refresh> Pacer::nack(Bytes p, Time now, std::chrono::milliseconds rtt) {
    p = rtcp_content(p);
    if (p.size() < 16 || p.size() % 4 || rtcp_kind(p) != 0x81cd)
        return {};
    auto id = get32(p, 8);
    auto found = sources.find(id);
    if (found == sources.end() || found->second.replacing)
        return {};
    auto &source = found->second;
    bool gone = false;
    for (size_t pos = 12; pos + 4 <= p.size(); pos += 4) {
        unsigned mask = (get16(p, pos + 2) << 1) | 1;
        for (unsigned bit = 0; bit <= 16; bit++) {
            if (!(mask & (1u << bit)))
                continue;
            const auto position = source.history.position(uint16_t(get16(p, pos) + bit));
            if (!position || *position < source.key_first || requested.contains({id, *position}))
                continue;
            const auto *original = source.history.find(*position);
            if (!original) {
                gone = true;
                continue;
            }
            // The request may have crossed with the packet or its last repair.
            const auto fate = feedback_log.fate(original->copy);
            if (fate == Feedback::Fate::Arrived ||
                (fate == Feedback::Fate::Unknown && original->repaired && now - *original->repaired < rtt))
                continue;
            repeat(id, source, *position);
        }
    }
    if (!gone && source.repair_bytes <= source.key_bytes)
        return {};
    source.replacing = true;
    return Refresh{id, discard_waiting(id)};
}
void Pacer::repeat(uint32_t primary, Source &source, uint64_t position) {
    const auto bytes = source.history.find(position)->packet.size() - 12;
    requested.emplace(primary, position);
    repairs.push_back({primary, position, bytes});
    source.repair_bytes += bytes;
    totals.pending_bytes += bytes;
    queued_payload += bytes + 2;
}
Time Pacer::probe(Time now) {
    if (!last_primary || !empty())
        return Time::max();
    // Longer stalls get fewer probes, because the path may keep all of them.
    const auto overdue = feedback_log.overdue();
    const auto next = std::max(overdue, last + std::max<Clock::duration>(50ms, (last - overdue) / 10));
    if (now <= next)
        return next;
    auto &source = sources.at(*last_primary);
    repeat(*last_primary, source, source.history.next() - 1);
    return Time::max();
}
std::optional<Pacer::Refresh> Pacer::keyframe_requested(uint32_t primary) {
    auto &source = sources.at(primary);
    if (source.replacing)
        return {};
    if (source.key_bytes) {
        const auto *last = source.history.find(source.key_last);
        if (source.key_last >= source.history.next() ||
            (last && feedback_log.fate(last->copy) == Feedback::Fate::Unknown))
            return {};
    }
    source.replacing = true;
    return Refresh{primary, discard_waiting(primary)};
}
size_t Pacer::keyframe(uint32_t primary, std::span<const binary> packets) {
    auto &source = sources.at(primary);
    const auto dropped = discard_waiting(primary);
    // A packet that waits for the socket still goes out first.
    source.key_first = source.history.next() + blocked(primary);
    source.key_last = source.key_first + packets.size() - 1;
    source.key_bytes = 0;
    for (const auto &packet : packets)
        source.key_bytes += packet.size() - 12;
    source.replacing = false;
    return dropped;
}
size_t Pacer::discard_waiting(uint32_t primary) {
    discard_repairs(primary);
    auto &source = sources.at(primary);
    size_t dropped = 0;
    const size_t kept = blocked(primary);
    while (source.waiting.size() > kept) {
        dropped += source.waiting.back().size() - 12;
        source.waiting.pop_back();
        --waiting_packets;
    }
    source.waiting_bytes -= dropped;
    queued_payload -= dropped;
    return dropped;
}
void Pacer::remove_request(const Request &request) {
    requested.erase({request.primary, request.position});
    sources.at(request.primary).repair_bytes -= request.bytes;
    totals.pending_bytes -= request.bytes;
    queued_payload -= request.bytes + 2;
}
void Pacer::discard_repairs(uint32_t primary) {
    // A repair that waits for the socket keeps its place.
    const auto first = repairs.begin() + (pending && !pending->info.original);
    repairs.erase(std::remove_if(first, repairs.end(),
                                 [&](const Request &request) {
                                     if (request.primary != primary)
                                         return false;
                                     remove_request(request);
                                     ++totals.discarded_packets;
                                     totals.discarded_bytes += request.bytes;
                                     return true;
                                 }),
                  repairs.end());
}
std::optional<std::pair<uint32_t, binary>> Pacer::take(Time now, Credit *credit) {
    if (pending)
        throw std::logic_error("a video write is pending");
    auto item = prepare(now);
    if (item) {
        auto &[id, packet] = *item;
        commit(id, get32(packet, 8) == id, packet.size() - 20, now, credit);
    }
    return item;
}

uint32_t Pacer::next_source() const {
    auto next = sources.end();
    for (auto item = sources.begin(); item != sources.end(); ++item)
        if (!item->second.waiting.empty() &&
            (next == sources.end() || item->second.waiting_bytes < next->second.waiting_bytes))
            next = item;
    return next->first;
}
void Pacer::release_front(Source &source, uint64_t copy) {
    const auto bytes = source.waiting.front().size() - 12;
    source.history.remember(std::move(source.waiting.front()), copy);
    source.waiting.pop_front();
    ++*source.sequence;
    --waiting_packets;
    source.waiting_bytes -= bytes;
    queued_payload -= bytes;
}

void Pacer::discard_pending() {
    const auto &info = pending->info;
    auto &source = sources.at(info.primary);
    if (info.original) {
        // Preserve the RTP gap so the receiver can request this packet.
        release_front(source, lost_copy);
    } else {
        auto request = repairs.front();
        repairs.pop_front();
        remove_request(request);
        source.history.discard_repair();
        ++totals.discarded_packets;
        totals.discarded_bytes += request.bytes;
    }
    pending.reset();
}

std::optional<std::pair<uint32_t, binary>> Pacer::prepare(Time now) {
    if (!ready(now))
        throw std::logic_error("packet is not due");
    while (!repairs.empty()) {
        auto request = repairs.front();
        auto &source = sources.at(request.primary);
        if (source.history.find(request.position))
            break;
        // A NACK processed during a blocked primary write may refer to the
        // oldest packet, evicted by that write once it was finally admitted.
        repairs.pop_front();
        remove_request(request);
        ++totals.discarded_packets;
        totals.discarded_bytes += request.bytes;
    }
    if (empty())
        return {};
    const bool original = repairs.empty();
    const auto id = original ? next_source() : repairs.front().primary;
    auto &source = sources.at(id);
    binary packet;
    if (original) {
        auto &input = source.waiting.front();
        put16(input, 2, *source.sequence);
        packet.resize(input.size() + 8);
        std::copy_n(input.begin(), 12, packet.begin());
        std::copy(input.begin() + 12, input.end(), packet.begin() + 20);
    } else {
        packet = source.history.prepare(repairs.front().position, source.repair_ssrc, source.repair_pt);
        packet.insert(packet.begin() + 12, 8, byte{0});
    }
    packet[0] |= byte{16};
    put16(packet, 12, 0xbede);
    put16(packet, 14, 1);
    packet[16] = byte{0x31};
    put16(packet, 17, feedback_log.next_sequence());
    return std::pair{id, std::move(packet)};
}

void Pacer::commit(uint32_t id, bool original, size_t payload, Time now, Credit *credit) {
    auto &source = sources.at(id);
    const auto copy = feedback_log.sent(now, payload);
    last_primary = id;
    source.last_copy = copy;
    if (original) {
        release_front(source, copy);
        totals.original += payload;
    } else {
        auto request = repairs.front();
        repairs.pop_front();
        remove_request(request);
        source.history.repaired(request.position, copy, now);
        totals.retransmitted += request.bytes;
    }
    auto pace = feedback_log.pacing();
    // The estimator specifies the largest packet train. The timer after it
    // waits for the *whole* debt to drain. A timer for each packet that fits
    // would keep shallow link queues occupied.
    const auto elapsed = std::chrono::duration<double>(now - last).count();
    // Repairs share the pacing rate but do not bring media up to date.
    behind_bytes += elapsed * prior_service;
    if (!media_waiting) {
        behind_bytes = std::min(0., behind_bytes);
        unused_bytes = 0;
    }
    if (original)
        behind_bytes -= payload;
    // Time after the debt cleared counts only while media is behind. The next
    // train uses it first. The rest shortens the wait after that train.
    const bool behind = behind_bytes > 0;
    const double lowest = behind ? -late_bytes : 0.;
    debt_bytes -= elapsed * prior_bytes_per_second;
    if (debt_bytes < lowest) {
        unused_bytes =
            behind ? std::min(lowest - debt_bytes, prior_bytes_per_second * late_train_seconds) : 0.;
        debt_bytes = lowest;
    }
    if (credit)
        *credit = {std::clamp(-debt_bytes, 0., double(payload)), 0};
    last = now;
    prior_bytes_per_second = pace.bps / 8.;
    prior_service = service_rate * feedback_log.kbps * 125;
    debt_bytes = std::min(debt_bytes + payload, prior_bytes_per_second * .500);
    const auto burst = train_limit(pace);
    // Use the same whole-byte rounding as the estimator's burst limit.
    const auto allowance = size_t(prior_bytes_per_second * late_train_seconds);
    late_bytes = std::max(0., allowance - burst);
    media_waiting = waiting_packets > 0;
    release = now;
    if (debt_bytes >= burst) {
        // Keep at least half the wait so that trains stay apart.
        double discount = std::min(unused_bytes, debt_bytes / 2);
        if (credit)
            credit->discount = discount;
        debt_bytes -= discount;
        unused_bytes = 0;
        release += std::chrono::ceil<Clock::duration>(
            std::chrono::duration<double>(debt_bytes / prior_bytes_per_second));
    }
}
} // namespace arc::rtp
