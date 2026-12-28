// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "worker_channel.hpp"
#include "broker_sessions.hpp"
#include "worker.pb.h"
#include "session.hpp"
#include "ring.hpp"
#include <functional>
#include <exception>
#include <vector>
#include <variant>
#include <stop_token>
#include <stdexcept>

namespace arc::direct {
// The service has already closed this connection. No more IPC is valid.
struct Terminated : std::runtime_error {
    Terminated() : std::runtime_error("transport connection ended") {}
};

// A transport-side session never receives a TLS socket or the host key.
// The session callback owns synchronous WebSocket operations on its thread.
class TransportSocket {
    struct Stream;
    std::unique_ptr<Stream> stream;
    explicit TransportSocket(std::unique_ptr<Stream>);
    friend class Transport;
    std::vector<desktoparc::v1::ControlMessage> control(const desktoparc::v1::ControlMessage *, bool forward);

  public:
    ~TransportSocket();
    std::string_view offer() const;
    const broker::Settings *broker_settings() const;
    void on_candidate(std::function<void(std::optional<std::string_view>)>, std::function<void()> wake);
    void answer(std::string_view local_sdp);
    void candidate(std::optional<std::string>);
    void mapping_notice(bool renewal_failed, bool endpoint_changed);
    // The service authorizes a track change in its control response.
    bool offer_pending() const;
    std::vector<desktoparc::v1::ControlMessage> resume_display(bool forward = false);
    // Service input and established audio on the session thread while waiting
    // for the remote answer. The callback must not perform signaling.
    std::string negotiate(std::string_view local_sdp, const std::function<void()> &progress = {});
    // One outstanding signaling read, shared with the next negotiation.
    void check_signaling(std::chrono::milliseconds timeout = {});
    std::string receive();
    void send(std::string_view message);
    std::vector<desktoparc::v1::ControlMessage> control(const desktoparc::v1::ControlMessage &);
    bool video_feedback(uint8_t display, bool keyframe, uint32_t bitrate_kbps, bool paused,
                        std::chrono::milliseconds rtt, float loss, double reserve);
    bool microphone(std::span<const std::byte> packet);
    bool input(std::span<const uint8_t> bytes);
    // The reader signals closure even while the worker is sleeping between
    // media records. A stop callback may only wake that worker.
    std::stop_token closed() const;
    struct Departure {
        std::string signal;
    };
    struct MediaReady {};
    struct Clipboard { std::string bytes; };
    struct Files { uint64_t grant; std::string bytes; };
    bool files(std::string_view packet);
    void files_consumed(uint64_t grant);
    bool clipboard(std::string_view packet);
    void clipboard_consumed();
    using Update =
        std::variant<desktoparc::v1::ControlMessage, desktoparc::v1::ParticipantPointer, Departure, MediaReady, Clipboard, Files,
                     desktoparc::v1::DisplayRequest, desktoparc::v1::CursorShape, desktoparc::v1::CursorPosition>;
    // Register before sign-in. Callbacks run on the pipe reader. Capture
    // shared queue state only and never call back into the socket.
    void on_session_update(std::function<void(Update)> deliver);
    // Route the synchronous reply through the same sink as other participants'
    // changes. This preserves service order when a handoff races a reply.
    void forward_control(const desktoparc::v1::ControlMessage &);
    bool presence(const desktoparc::v1::PresencePointer &);
    void on_gamepad_feedback(std::function<void(std::string)> deliver);
    // A device failure produces a GamepadStatus to send over control.
    std::optional<desktoparc::v1::ControlMessage> gamepad(std::string_view packet);
    // Deliver a single complete agent record, acknowledging only after
    // consumption. An empty read returns false and arms a MediaReady update.
    // Between 64 KiB reads the session can forward input without waiting
    // for the remainder of a large keyframe.
    bool media(const std::function<void(arc::ipc::Frame)> &consume,
               const std::function<void()> &between_chunks = {}, bool audio_only = false);
};

class Transport {
  public:
    using Session = std::function<void(TransportSocket &)>;
    struct BrokerChannel {
        using Event = desktoparc::worker::v1::BrokerEvent;
        using Snapshot = desktoparc::worker::v1::BrokerSnapshot;
        using Presence = desktoparc::worker::v1::BrokerPresence;
        BrokerSessions &sessions;
        BrokerSessions::Launch launch;
        BrokerSessions::Run run;
        broker::Authenticate authenticate;
        std::function<Snapshot(Event::Kind, std::string)> report;
        std::function<void(std::function<void(Presence)>)> subscribe;
    };
    using Broker = std::function<void(const desktoparc::worker::v1::BrokerOpen &, const BrokerChannel &,
                                      std::stop_token)>;
    using Failure = std::function<void(std::exception_ptr)>;
    // Own the worker pipe reader on the calling thread. Each connection
    // runs independently. Peer errors end one session, pipe errors end all.
    static void run(arc::ipc::WorkerChannel &, Session, Failure, Broker = {});
};
} // namespace arc::direct
