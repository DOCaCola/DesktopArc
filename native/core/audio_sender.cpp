// SPDX-License-Identifier: MPL-2.0
#include "audio_sender.hpp"
#include "audio.hpp"

namespace arc::rtp {
namespace {
constexpr auto lifetime = 100ms;
constexpr auto capacity = lifetime.count() * audio::sample_rate / (1000 * audio::frame_samples);
}
AudioSender::AudioSender(uint32_t source, std::string name, unsigned type)
    : packetizer(std::make_shared<rtc::RtpPacketizationConfig>(source, std::move(name), type,
                                                               audio::sample_rate)) {}

void AudioSender::expire(Time now) {
    while (!frames.empty() && now - frames.front().queued >= lifetime) {
        frames.pop_front();
        ++lost;
    }
}

void AudioSender::discard() {
    lost += frames.size();
    frames.clear();
}

void AudioSender::enqueue(binary data, uint32_t timestamp, Time now) {
    expire(now);
    if (frames.size() == capacity) {
        frames.pop_front();
        ++lost;
    }
    packetizer.rtpConfig->timestamp = timestamp;
    rtc::message_vector packets{rtc::make_message(std::move(data))};
    packetizer.outgoing(packets, {});
    frames.push_back({now, rtc::PendingRtp(std::move(*packets.front()))});
}

bool AudioSender::flush(rtc::Track &track, Time now) {
    expire(now);
    while (!frames.empty()) {
        auto result = track.trySendRtp(frames.front().datagram);
        if (result == rtc::RtpWrite::Blocked)
            return false;
        lost += result == rtc::RtpWrite::Dropped;
        frames.pop_front();
    }
    return true;
}
} // namespace arc::rtp
