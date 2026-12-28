// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "media.hpp"
#include "session_status.hpp"
#include "session_wake.hpp"
#include "video_receiver.hpp"

namespace arc::client {
// Display status and the signed offer arrive on independent channels.
// Apply both on the session worker. RTC callbacks record transport arrivals
// and enqueue datagrams for the subscribed tracks.
class MediaTracks {
    struct Inbox;
    struct Display;
    struct Sound;
    std::unique_ptr<Sound> sound;
    bool blocked = false;
    void resume_writes();
    void poll_audio();
    EncodedSink &media;
    std::shared_ptr<SessionWake> session;
    std::shared_ptr<Inbox> inbox;
    std::map<std::string, std::unique_ptr<Display>> displays;
    std::bitset<max_displays> paused;
    rtp::Time next_report{};
    uint64_t overruns = 0;
    // The start that fills the tracks. Empty while no agent runs.
    std::optional<uint64_t> stream;
    bool started = false;
    void send_feedback(Display &, rtc::binary packet);
    void bind(Display &, const rtc::Description::Media &, std::shared_ptr<rtc::Track>);

  public:
    Reception reception;
    Clock::time_point last_media{};
    MediaTracks(EncodedSink &media, rtc::PeerConnection &connection, std::shared_ptr<SessionWake> wake);
    ~MediaTracks();
    MediaTracks(const MediaTracks &) = delete;
    MediaTracks &operator=(const MediaTracks &) = delete;
    uint64_t queue_overruns() const { return overruns; }
    void update(const desktoparc::v1::DisplayStatus &status);
    void start(const desktoparc::v1::VideoStart &);
    // The displays whose last picture belongs to the current stream
    std::bitset<max_displays> current() const;
    // Called on the signaling thread between installing the signed offer
    // and generating the answer. Publish the exact routes to the worker.
    void negotiate(rtc::Description offer);
    rtp::Time poll();
    bool microphone_ready() const;
    void service_microphone(bool enabled);
    void send_microphone(std::span<const uint8_t> packet);
    void agent_stopped();
    void pause(uint32_t display, bool value);
    void request_keyframe(uint32_t display);
};
} // namespace arc::client
