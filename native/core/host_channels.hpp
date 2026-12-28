// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "direct_transport.hpp"
#include "channels.hpp"
#include <deque>
#include <mutex>
#include "audio_sender.hpp"
#include "session_wake.hpp"
#include <rtc/rtc.hpp>

namespace arc::direct {
// The client creates the channels. Their arrival order is unrelated to the
// protocol order used for priorities and per-channel queues.
class RemoteChannels {
    std::mutex mutex;
    arc::Channels streams{};
  public:
    void add(std::shared_ptr<rtc::DataChannel>, std::shared_ptr<SessionWake>);
    std::optional<arc::Channels> ready();
    std::shared_ptr<rtc::DataChannel> get(std::string_view label);
};

// The pipe reader only publishes messages. The session thread writes SCTP
// in service order and keeps the latest pointer independently for each peer.
class HostChannels {
    struct Inbox;
    std::shared_ptr<Inbox> inbox;
    TransportSocket &stream;
    std::unique_ptr<ChannelWriter> writer;
    uint64_t controls = 0, audio_after = 0;
    Clock::time_point next_share{};
    void reset_transfers();
    struct Microphone {
        uint32_t source;
        unsigned payload_type;
        std::optional<uint16_t> sequence;
    };
    std::optional<Microphone> microphone;
    struct Sound {
        std::shared_ptr<rtc::Track> track;
        uint32_t source;
        int payload_type;
        rtp::AudioSender sender{source, "sound", unsigned(payload_type)};
        uint32_t timestamp = 0;
    };
    std::optional<Sound> sound;
    std::string pending_clipboard, pending_files;
    // The shapes that this client keeps, in the order their pixels left. It
    // applies the same rule to the pixels that it receives.
    static constexpr size_t max_shapes = 64;
    std::deque<uint64_t> shapes;
    void send_pointer(Clock::time_point now);
    bool ended = false;
    std::stop_token closing;
    std::stop_callback<std::function<void()>> notify_close;

  public:
    HostChannels(TransportSocket &, std::shared_ptr<SessionWake>);
    HostChannels(const HostChannels &) = delete;
    HostChannels &operator=(const HostChannels &) = delete;
    bool closed() const { return ended || closing.stop_requested(); }
    // Consume the wake once, then drain TransportSocket::media until empty.
    bool take_media_ready();
    std::optional<desktoparc::v1::DisplayRequest> take_reselection();
    // Drain in service order. A layout can change without another offer.
    std::optional<desktoparc::v1::DisplayStatus> take_layout();
    void forward(const desktoparc::v1::ControlMessage &);
    // To the client, behind the messages that the service already sent.
    void send(desktoparc::v1::ControlMessage);
    // Apply after each accepted answer. Drain on the session thread.
    void negotiate_audio(std::shared_ptr<rtc::Track>, const rtc::Description &answer);
    void send_audio(const arc::ipc::Frame &);
    bool resume_audio();
    bool receive_microphone(rtc::Track &);
    bool clipboard(rtc::DataChannel &);
    bool files(rtc::DataChannel &);
    bool receive_gamepad(rtc::DataChannel &);
    bool receive_presence(rtc::DataChannel &);
    // Call after notification and on writable edges. Returns true if there
    // may be more immediately writable data.
    bool flush();
    ChannelWriter &attach(rtc::PeerConnection &, arc::Channels);
    [[nodiscard]] Clock::time_point no_video(Clock::time_point now);
};
} // namespace arc::direct
