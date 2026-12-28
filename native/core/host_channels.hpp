// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "direct_transport.hpp"
#include "audio_sender.hpp"
#include "session_wake.hpp"
#include <rtc/rtc.hpp>

namespace arc::direct {
// The pipe reader only publishes messages. The session thread writes SCTP
// in service order and keeps the latest pointer independently for each peer.
class HostChannels {
    struct Inbox;
    std::shared_ptr<Inbox> inbox;
    TransportSocket &stream;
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
    // Apply after each accepted answer. Drain on the session thread.
    void negotiate_audio(std::shared_ptr<rtc::Track>, const rtc::Description &answer);
    void send_audio(const arc::ipc::Frame &);
    bool resume_audio();
    bool receive_microphone(rtc::Track &);
    bool clipboard(rtc::DataChannel &);
    bool files(rtc::DataChannel &);
    bool receive_presence(rtc::DataChannel &);
    // Call after notification and on writable edges. Returns true if there
    // may be more immediately writable data.
    bool flush(rtc::DataChannel &control, rtc::DataChannel *presence);
};
} // namespace arc::direct
