// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "feedback.hpp"
#include "reports.hpp"

namespace arc::rtp {
// One per negotiated display. Serialize receive and poll with the other
// displays using the session's transport-wide arrival log. Destroy the
// receiver on track replacement so repairs cannot span two negotiations.
class VideoReceiver {
    VideoRoute route;
    uint32_t local;
    ArrivalLog &arrivals;
    Reports reports;
    Reorder reorder;
    Time now, next_probe;
    bool awaiting = true;
    uint64_t repair_count = 0;
    std::optional<Time> retry;
    binary requests;
    struct FeedbackPacket {
        Time queued;
        binary data;
    };
    std::deque<FeedbackPacket> feedback_queue;
    std::function<void(binary)> send;
    std::function<void(Frame)> output;
    void missing(uint16_t sequence);
    void flush_requests();
    void request();

  public:
    VideoReceiver(VideoRoute route, VideoCodec codec, uint32_t local, ArrivalLog &arrivals, Time start,
                  std::function<void(binary)> send, std::function<void(Frame)> output);
    VideoReceiver(const VideoReceiver &) = delete;
    VideoReceiver &operator=(const VideoReceiver &) = delete;
    // Observers used by the simulator. The decoder only receives output.
    std::function<void()> lost;
    std::function<void(const Frame &)> skipped;
    // Owned by one receiver binding. A renegotiated display cannot
    // accidentally send old feedback on a replacement track.
    std::function<void(unsigned, bool)> feedback_result;
    void queue_feedback(binary packet, Time now);
    bool flush_feedback(rtc::Track &track, Time now);
    void receive(Packet packet, Time arrival);
    void control(Bytes compound, Time arrival);
    void poll(Time time);
    void request_keyframe(Time time);
    // A resume message already requests an independent picture. Give it
    // one normal retry interval before sending a PLI if the picture is lost.
    void expect_keyframe(Time time) {
        awaiting = true;
        retry = time + 500ms;
    }
    Time due() const { return std::min({next_probe, retry.value_or(Time::max()), reorder.due()}); }
    size_t pending() const { return reorder.pending(); }
    uint64_t repairs() const { return repair_count; }
};
} // namespace arc::rtp
