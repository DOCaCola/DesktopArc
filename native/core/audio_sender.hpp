// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "rtp.hpp"

namespace arc::rtp {
// One Opus stream on the session worker. Never send more than 100 ms of
// backlog into the playout buffer. Keep advancing RTP time and sequence
// across expiry so the decoder can detect a discontinuity.
class AudioSender {
    struct Frame {
        Time queued;
        rtc::PendingRtp datagram;
    };
    rtc::OpusRtpPacketizer packetizer;
    std::deque<Frame> frames;
    uint64_t lost = 0;
    void expire(Time now);

  public:
    AudioSender(uint32_t source, std::string name, unsigned type);
    void enqueue(binary data, uint32_t timestamp, Time now);
    void discard();
    bool waiting() const { return !frames.empty(); }
    uint64_t dropped() const { return lost; }
    // False means wait for the next socket notification before any media.
    bool flush(rtc::Track &track, Time now);
};
} // namespace arc::rtp
