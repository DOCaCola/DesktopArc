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
    sources.emplace(primary, Source{repair, repair_pt, {}, {}});
}
bool Pacer::RepairWindow::blocked(Time now) {
    // Match str0m 6fb25085 StreamTx's per-source RTX policy. Check before
    // release, including on original sends during a loss-free interval.
    if (now >= next_check) {
        next_check = now + 50ms;
        while (!samples.empty() && now - samples.front().at > 1s) {
            original -= samples.front().original;
            repair -= samples.front().repair;
            samples.pop_front();
        }
        // repair / (original + repair) > 15%. Equality is permitted.
        limited = 17 * repair > 3 * original;
    }
    return limited;
}
void Pacer::RepairWindow::sent(Time now, size_t bytes, bool retransmission) {
    if (samples.empty() || samples.back().at != now)
        samples.push_back({now, 0, 0});
    auto &sample = samples.back();
    if (retransmission) {
        repair += bytes;
        sample.repair += bytes;
    } else {
        original += bytes;
        sample.original += bytes;
    }
}
void Pacer::enqueue(binary packet) {
    // Extensions are assigned at release. The input is a packetizer output.
    if (packet.size() <= 12 || packet[0] != byte{0x80} || !sources.contains(get32(packet, 8)))
        throw std::invalid_argument("expected registered primary RTP with a fixed header");
    if (!available_packets())
        throw std::length_error("pacer capacity exceeded");
    auto source = get32(packet, 8);
    media.push_back({source, std::move(packet)});
    queued_payload += media.back().packet.size() - 12;
}
void Pacer::nack(Bytes p, Time now, std::chrono::milliseconds rtt) {
    p = rtcp_content(p);
    if (p.size() < 16 || p.size() % 4 || rtcp_kind(p) != 0x81cd)
        return;
    auto id = get32(p, 8);
    auto found = sources.find(id);
    if (found == sources.end())
        return;
    auto &source = found->second;
    for (size_t pos = 12; pos + 4 <= p.size(); pos += 4) {
        unsigned mask = (get16(p, pos + 2) << 1) | 1;
        for (unsigned bit = 0; bit <= 16 && repairs.size() < 4000; bit++) {
            uint16_t seq = get16(p, pos) + bit;
            if (!(mask & (1u << bit)) || requested.contains({id, seq}))
                continue;
            if (auto bytes = source.history.repair_size(seq, now, rtt)) {
                requested.emplace(id, seq);
                repairs.push_back({id, seq, *bytes});
                totals.pending_bytes += *bytes;
                queued_payload += *bytes + 2;
            }
        }
    }
}
void Pacer::remove_request(const Request &request) {
    requested.erase({request.primary, request.sequence});
    totals.pending_bytes -= request.bytes;
    queued_payload -= request.bytes + 2;
}
void Pacer::discard_repairs(uint32_t primary) {
    std::erase_if(repairs, [&](const Request &request) {
        if (request.primary != primary)
            return false;
        remove_request(request);
        ++totals.discarded_packets;
        totals.discarded_bytes += request.bytes;
        return true;
    });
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

void Pacer::discard_pending() {
    const auto &info = pending->info;
    auto &source = sources.at(info.primary);
    if (info.original) {
        // Preserve the RTP gap so the receiver can request this packet.
        source.history.remember(std::move(media.front().packet));
        media.pop_front();
        queued_payload -= info.payload;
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
        if (source.window.blocked(now)) {
            discard_repairs(request.primary);
        } else if (!source.history.contains(request.sequence)) {
            // A NACK processed during a blocked primary write may refer to the
            // oldest packet, evicted by that write once it was finally admitted.
            repairs.pop_front();
            remove_request(request);
            ++totals.discarded_packets;
            totals.discarded_bytes += request.bytes;
        } else {
            break;
        }
    }
    if (empty())
        return {};
    const bool original = repairs.empty();
    const auto id = original ? media.front().primary : repairs.front().primary;
    auto &source = sources.at(id);
    binary packet;
    if (original) {
        const auto &input = media.front().packet;
        packet.resize(input.size() + 8);
        std::copy_n(input.begin(), 12, packet.begin());
        std::copy(input.begin() + 12, input.end(), packet.begin() + 20);
    } else {
        packet = source.history.prepare(repairs.front().sequence, source.repair_ssrc, source.repair_pt);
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
    source.window.blocked(now);
    if (original) {
        source.history.remember(std::move(media.front().packet));
        media.pop_front();
        queued_payload -= payload;
        source.window.sent(now, payload, false);
        totals.original += payload;
    } else {
        auto request = repairs.front();
        repairs.pop_front();
        remove_request(request);
        source.history.accepted(request.sequence, now);
        source.window.sent(now, request.bytes, true);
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
    media_waiting = !media.empty();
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
    feedback_log.sent(now, payload);
}
} // namespace arc::rtp
