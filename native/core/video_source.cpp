// SPDX-License-Identifier: MPL-2.0
#include "video_source.hpp"
#include "annex_b.hpp"
namespace arc::rtp {
bool FeedbackInbox::handles(Bytes part) const {
    const auto type = unsigned(part[1]);
    if (type == 205 || type == 206) {
        if (video.empty() || part.size() < 12)
            return true;
        // Transport-wide feedback and FIR can have a zero media SSRC.
        const auto target = get32(part, 8);
        return !target || owns(target);
    }
    if (video.empty() || part.size() < 8)
        return false;
    // A standalone reference time report identifies the receiver, not a
    // local track. Receiver report blocks instead identify the sender.
    if (type == 207)
        return std::ranges::find(video, get32(part, 4), &Route::receiver) != video.end();
    if (type == 201) {
        const auto blocks = unsigned(part[0]) & 31;
        for (size_t i = 0; i < blocks && 8 + 24 * (i + 1) <= part.size(); ++i)
            if (owns(get32(part, 8 + 24 * i)))
                return true;
    }
    return false;
}
void FeedbackInbox::incoming(rtc::message_vector &messages, const rtc::message_callback &) {
    const auto arrival = Clock::now();
    bool notify = false;
    std::erase_if(messages, [&](const auto &message) {
        if (message->type != rtc::Message::Control)
            return false;
        Bytes bytes = *message;
        // Validate the entire compound before delivering any of its parts.
        std::vector<Bytes> selected;
        binary remaining;
        while (!bytes.empty()) {
            if (bytes.size() < 4)
                return true;
            const size_t length = 4 * (1 + get16(bytes, 2));
            if (length > bytes.size())
                return true;
            auto part = bytes.first(length);
            auto content = rtcp_content(part);
            if (content.empty())
                return true;
            if (handles(content)) {
                selected.push_back(part);
                // One RR may acknowledge video and audio together. Reports
                // filters its own source. Retain the other blocks for audio.
                if (content[1] == byte{201}) {
                    const auto count = unsigned(content[0]) & 31;
                    const auto start = remaining.size();
                    unsigned kept = 0;
                    for (size_t i = 0; i < count && 8 + 24 * (i + 1) <= content.size(); ++i) {
                        auto block = content.subspan(8 + 24 * i, 24);
                        if (owns(get32(block, 0)))
                            continue;
                        if (!kept++)
                            remaining.insert(remaining.end(), content.begin(), content.begin() + 8);
                        remaining.insert(remaining.end(), block.begin(), block.end());
                    }
                    if (kept) {
                        remaining[start] = byte(0x80 | kept);
                        put16(remaining, start + 2, 1 + 6 * kept);
                    }
                }
            } else {
                remaining.insert(remaining.end(), part.begin(), part.end());
            }
            bytes = bytes.subspan(length);
        }
        if (selected.empty())
            return false;
        {
            std::lock_guard guard(lock);
            notify |= packets.empty();
            for (auto part : selected) {
                if (packets.size() >= 4096) {
                    overflow = true;
                    break;
                }
                packets.push_back({arrival, binary(part.begin(), part.end())});
            }
        }
        if (remaining.empty())
            return true;
        message->swap(remaining);
        return false;
    });
    if (notify && wake)
        wake();
}
std::deque<FeedbackInbox::Datagram> FeedbackInbox::take() {
    std::lock_guard guard(lock);
    if (overflow)
        throw std::length_error("feedback queue overflow");
    return std::exchange(packets, {});
}

VideoSource::VideoSource(Pacer &pacer, VideoRoute route, VideoCodec codec, const std::string &name)
    : pacer(pacer), codec(codec) {
    if (!route.rtx || route.pt > 127 || route.pt == route.rtx->pt)
        throw std::invalid_argument("invalid video payload types");
    config = std::make_shared<rtc::RtpPacketizationConfig>(route.primary, name, route.pt, 90000);
    if (codec == VideoCodec::AV1)
        av1 = std::make_unique<rtc::AV1RtpPacketizer>(
            rtc::AV1RtpPacketizer::Packetization::TemporalUnit, config, video_payload_limit);
    pacer.add(route.primary, route.rtx->ssrc, route.rtx->pt);
}
std::vector<binary> VideoSource::packetize(binary data, uint32_t timestamp) {
    if (codec != VideoCodec::AV1) {
        auto packets = packetize_annex_b(codec, data, config->ssrc, config->payloadType,
                                         config->sequenceNumber, timestamp, pacer.available_packets());
        config->sequenceNumber = uint16_t(config->sequenceNumber + packets.size());
        return packets;
    }
    config->timestamp = timestamp;
    rtc::message_vector messages{rtc::make_message(std::move(data))};
    av1->outgoing(messages, [](auto) {});
    if (messages.empty())
        throw std::invalid_argument("empty video frame");
    if (messages.size() > pacer.available_packets())
        throw std::length_error("frame exceeds available pacer capacity");
    std::vector<binary> packets;
    packets.reserve(messages.size());
    for (auto &message : messages)
        packets.push_back(std::move(*message));
    return packets;
}
size_t VideoSource::enqueue(binary data, uint32_t timestamp, bool key, Time *packetized) {
    if (!key && pacer.replacing(config->ssrc))
        return data.size();
    auto packets = packetize(std::move(data), timestamp);
    if (packetized)
        *packetized = Clock::now();
    const auto dropped = key ? pacer.keyframe(config->ssrc, packets) : 0;
    for (auto &packet : packets)
        pacer.enqueue(std::move(packet));
    return dropped;
}
} // namespace arc::rtp
