// SPDX-License-Identifier: MPL-2.0
#include "pacer.hpp"
#include "video_receiver.hpp"

namespace arc::rtp {
std::optional<Pacer::Transmission> Pacer::send(Time now, const Resolve &resolve, Credit *credit) {
    if (!pending) {
        auto item = prepare(now);
        if (!item)
            return {};
        auto &[id, packet] = *item;
        bool original = get32(packet, 8) == id;
        Transmission info{id, get32(packet, 4), packet.size() - 20, original,
                          original && bool(unsigned(packet[1]) & 128),
                          uint16_t(original ? 0 : get16(packet, 20)), std::min(release, now), Clock::now(), {}};
        pending.emplace(Pending{info, rtc::PendingRtp(std::move(packet))});
    } else if (now < release) {
        throw std::logic_error("retry is not due");
    }
    auto &info = pending->info;
    rtc::RtpWrite result;
    try {
        result = resolve(info.primary).trySendRtp(pending->datagram);
    } catch (...) {
        discard_pending();
        throw;
    }
    if (result == rtc::RtpWrite::Dropped) {
        auto dropped = info;
        dropped.dropped = true;
        discard_pending();
        return dropped;
    }
    if (result == rtc::RtpWrite::Blocked) {
        ++info.blocked;
        // Yield to the same event loop that handles feedback, capture,
        // reports and cancellation. Never wait inside the socket writer.
        release = Time::max();
        return {};
    }
    info.accepted = Clock::now();
    // Keep the normal release clock identical to the deterministic path.
    // Charge a blocked packet only when it finally leaves the sender.
    commit(info.primary, info.original, info.payload, info.blocked ? info.accepted : now, credit);
    auto sent = info;
    pending.reset();
    return sent;
}

bool Reports::flush(rtc::Track &track, Time now) {
    if (!reply.empty()) {
        auto delay = std::chrono::duration<double>(now - reference_arrival).count();
        put32(reply, 20, uint32_t(std::clamp(delay * 65536., 0., double(UINT32_MAX))));
        rtc::PendingRtp packet(reply);
        if (track.trySendRtp(packet) == rtc::RtpWrite::Blocked)
            return false;
        reply.clear();
        last_report = now;
    }
    if (sender_due && sent_packets) {
        rtc::PendingRtp packet(sender_report(now));
        auto result = track.trySendRtp(packet);
        if (result != rtc::RtpWrite::Accepted)
            pending.pop_back();
        if (result == rtc::RtpWrite::Blocked)
            return false;
        last_report = now;
    }
    sender_due = false;
    if (empty_due) {
        rtc::PendingRtp packet(empty_report());
        if (track.trySendRtp(packet) == rtc::RtpWrite::Blocked)
            return false;
        last_report = now;
    }
    empty_due = false;
    return true;
}

void VideoReceiver::queue_feedback(binary packet, Time queued) {
    // Limit each display independently if the network stops making progress.
    if (feedback_queue.size() == 128) {
        if (feedback_result)
            feedback_result(rtcp_kind(feedback_queue.front().data), false);
        feedback_queue.pop_front();
    }
    feedback_queue.push_back({queued, std::move(packet)});
}

bool VideoReceiver::flush_feedback(rtc::Track &track, Time now) {
    while (!feedback_queue.empty()) {
        auto &[queued, data] = feedback_queue.front();
        auto kind = rtcp_kind(data);
        auto elapsed = now - queued;
        bool sent = false;
        // The next probe and keyframe retry supersede stale feedback.
        if (elapsed < 500ms) {
            if (kind == 0x81c9)
                put32(data, 28, uint32_t(std::chrono::duration<double>(elapsed).count() * 65536.));
            if (kind == 0x80cf && data[8] == byte{4} && elapsed > Clock::duration::zero())
                reports.refresh_reference(data, now);
            rtc::PendingRtp packet(data);
            auto result = track.trySendRtp(packet);
            if (result == rtc::RtpWrite::Blocked)
                return false;
            sent = result == rtc::RtpWrite::Accepted;
        }
        if (feedback_result)
            feedback_result(kind, sent);
        feedback_queue.pop_front();
    }
    return true;
}
} // namespace arc::rtp
