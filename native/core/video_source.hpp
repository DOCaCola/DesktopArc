// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "pacer.hpp"
#include <functional>
#include <mutex>
namespace arc::rtp {
// The peer connection is the owner of the transport feedback sequence
// space. Consume each feedback datagram once, before per-track dispatch.
// Route video receiver reports here as well when the sender owns a video source.
class FeedbackInbox final : public rtc::MediaHandler {
  public:
    FeedbackInbox() = default;
    FeedbackInbox(uint32_t source, uint32_t receiver, std::function<void()> notify)
        : video(Route{source, receiver}), wake(std::move(notify)) {}
    struct Datagram {
        Time arrival;
        binary packet;
    };
    void incoming(rtc::message_vector &messages, const rtc::message_callback &) override;
    std::deque<Datagram> take();

  private:
    struct Route {
        uint32_t source, receiver;
    };
    std::optional<Route> video;
    std::function<void()> wake;
    bool handles(Bytes) const;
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
    std::vector<binary> packetize(binary data, uint32_t timestamp);

  public:
    VideoSource(Pacer &pacer, VideoRoute route, VideoCodec codec, const std::string &name);
    // Queues one encoded picture. A keyframe replaces everything older that
    // still waits, and while the receiver needs one, other pictures are dropped.
    // Returns how many bytes no longer have to be sent, for the capture budget.
    size_t enqueue(binary data, uint32_t timestamp, bool key, Time *packetized = nullptr);
};
} // namespace arc::rtp
