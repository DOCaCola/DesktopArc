// SPDX-License-Identifier: MPL-2.0
#include "video_source.hpp"
#include "annex_b.hpp"
namespace arc::rtp {
void FeedbackInbox::incoming(rtc::message_vector &messages, const rtc::message_callback &) {
    auto now = Clock::now();
    std::erase_if(messages, [&](const auto &message) {
        if (message->type != rtc::Message::Control)
            return false;
        Bytes bytes = *message;
        // Validate the entire compound before delivering any of its parts.
        bool found = false;
        while (!bytes.empty()) {
            if (bytes.size() < 4)
                return true;
            auto length = 4 * (1 + get16(bytes, 2));
            if (length > bytes.size() || rtcp_content(bytes.first(length)).empty())
                return true;
            found |= bytes[1] == byte{205} || bytes[1] == byte{206};
            bytes = bytes.subspan(length);
        }
        if (!found)
            return false;
        binary remaining;
        bytes = *message;
        std::lock_guard guard(lock);
        while (!bytes.empty()) {
            auto part = bytes.first(4 * (1 + get16(bytes, 2)));
            if (part[1] == byte{205} || part[1] == byte{206}) {
                if (packets.size() >= 4096)
                    overflow = true;
                else
                    packets.push_back({now, binary(part.begin(), part.end())});
            } else
                remaining.insert(remaining.end(), part.begin(), part.end());
            bytes = bytes.subspan(part.size());
        }
        if (remaining.empty())
            return true;
        message->swap(remaining);
        return false;
    });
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
