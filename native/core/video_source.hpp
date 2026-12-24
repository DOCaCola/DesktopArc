// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "pacer.hpp"
#include <mutex>
namespace arc::rtp {
// The peer connection is the owner of the transport feedback sequence
// space. Consume each feedback datagram once, before per-track dispatch.
// Leave audio RTP, video RTP and non-feedback reports to their handlers.
class FeedbackInbox final : public rtc::MediaHandler {
  public:
    struct Datagram {
        Time arrival;
        binary packet;
    };
    void incoming(rtc::message_vector &messages, const rtc::message_callback &) override;
    std::deque<Datagram> take();

  private:
    std::mutex lock;
    std::deque<Datagram> packets;
    bool overflow = false;
};

// Each display has its own packetizer. All packet trains, including
// retransmissions, are released from the session's single pacer.
class VideoSource {
    Pacer &pacer;
    VideoCodec codec;
    std::shared_ptr<rtc::RtpPacketizationConfig> config;
    std::unique_ptr<rtc::AV1RtpPacketizer> av1;

  public:
    VideoSource(Pacer &pacer, VideoRoute route, VideoCodec codec, const std::string &name);
    void enqueue(binary data, uint32_t timestamp, Time *packetized = nullptr);
};
} // namespace arc::rtp
