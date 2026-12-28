// SPDX-License-Identifier: MPL-2.0
#include "control_secrets.hpp"
#include "network_session.hpp"
#include "host_channels.hpp"
#include "video.hpp"
#include "broker_ice.hpp"

namespace arc::direct {
namespace pb = desktoparc::v1;
using namespace std::chrono_literals;


void session(TransportSocket &stream, const ice::Options &defaults) {
    auto route = stream.broker_settings();
    auto settings = route ? broker::ice_options(*route, defaults.ports, defaults.bind) : defaults;
    auto wake = std::make_shared<SessionWake>();
    auto notify = [wake] { wake->notify(); };
    auto data = std::make_shared<RemoteChannels>();
    HostChannels channels(stream, wake);
    auto config = settings.configuration();
    config.pacedWritable = [wake] { wake->signal_writable(); };
    rtc::PeerConnection connection(config);
    connection.onDataChannel([data, wake](auto channel) { data->add(channel, wake); });
    connection.onGatheringStateChange([notify](auto) { notify(); });
    connection.onLocalCandidate([notify](auto) { notify(); });
    connection.onStateChange([notify](auto) { notify(); });
    ice::RemoteCandidates remote_candidates(connection);
    if (route)
        stream.on_candidate([&](auto line) { remote_candidates.receive(line); }, notify);
    remote_candidates.install(rtc::Description(std::string(stream.offer()), rtc::Description::Type::Offer));
    connection.setLocalDescription(rtc::Description::Type::Answer);
    auto until = Clock::now() + 10s;
    auto wait = [&] {
        if (channels.closed() || Clock::now() >= until || !wake->wait(until))
            throw std::runtime_error("RTC setup ended");
    };
    // Keep the worker and its lease inside the lifetime of this ICE socket.
    // Send ordinary candidates immediately, even if the gateway is slow.
    std::optional<ice::LocalCandidates> candidates;
    if (route || (settings.mapping_gateway && settings.policy != ice::Policy::RelayOnly))
        candidates.emplace(settings.mapping_gateway, notify);
    else
        while (connection.gatheringState() != rtc::PeerConnection::GatheringState::Complete)
            wait();
    auto description = [&] {
        auto local = connection.localDescription().value();
        // One candidate stream per ICE generation, including media renegotiations.
        if (candidates)
            local.extractCandidates();
        return std::string(local);
    };
    stream.answer(description());
    auto update_mapping = [&] {
        if (!candidates)
            return;
        candidates->poll(connection, [&](auto line) { stream.candidate(std::move(line)); });
        // Only ICE and session liveness can tell whether the selected path still works.
        auto notices = candidates->take_notices();
        if (notices.renewal_failed || notices.endpoint_changed)
            stream.mapping_notice(notices.renewal_failed, notices.endpoint_changed);
    };
    std::optional<arc::Channels> opened;
    while (true) {
        update_mapping();
        if (route)
            stream.check_signaling();
        opened = data->ready();
        if (opened)
            break;
        wait();
    }
    connection.onSctpWritable(notify);
    auto &writer = channels.attach(connection, std::move(*opened));
    auto control = data->get("control");
    auto gamepad = data->get("gamepad");

    std::unique_ptr<Video> video;
    pb::StreamSettings preferences;
    std::shared_ptr<rtc::Track> sound;
    auto forward_input = [&] {
        bool received = channels.receive_gamepad(*gamepad);
        for (auto label : {"input", "pointer", "pen"}) {
            if (auto input = data->get(label)) {
                if (auto packet = input->receive()) {
                    auto &bytes = std::get<rtc::binary>(*packet);
                    stream.input({reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()});
                    received = true;
                }
            }
        }
        return received;
    };
    auto announce = [&] {
        if (auto start = video->take_start())
            channels.send(std::move(*start));
    };
    auto apply_layouts = [&]() -> std::optional<pb::DisplayStatus> {
        while (auto layout = channels.take_layout()) {
            if (!video || !video->show(*layout))
                return layout;
            announce();
        }
        return {};
    };
    // Includes asynchronous removal and requests that reuse existing MIDs.
    auto follow_layouts = [&] {
        if (apply_layouts())
            throw std::invalid_argument("unnegotiated display track");
    };
    bool read_media = false;
    while (!channels.closed() && !control->isClosed()) {
        stream.check_signaling();
        if (connection.state() == rtc::PeerConnection::State::Failed)
            return;
        update_mapping();
        auto presence = data->get("presence");
        bool work = channels.flush();
        if (channels.closed())
            return;
        pb::ControlMessage command;
        ControlSecrets erase{command};
        const bool restoring = channels.take_reselection().has_value();
        if (auto packet = restoring ? std::nullopt : control->receive()) {
            auto &bytes = std::get<rtc::binary>(*packet);
            Wipe clear(bytes);
            if (bytes.size() > 65536 || !command.ParseFromArray(bytes.data(), int(bytes.size())) ||
                command.body_case() == pb::ControlMessage::BODY_NOT_SET)
                throw std::invalid_argument("malformed control message");
        }
        if (restoring || command.body_case() != pb::ControlMessage::BODY_NOT_SET) {
            if (command.has_stream_settings()) {
                preferences = command.stream_settings();
                if (video)
                    video->configure(preferences);
            }
            if (restoring)
                stream.resume_display(true);
            else
                channels.forward(command);
            channels.flush();
            work = true;
            if (stream.offer_pending()) {
                auto layout = apply_layouts();
                if (!layout)
                    throw std::invalid_argument("missing video layout");
                const bool continuing = bool(video);
                if (!video) {
                    video = std::make_unique<Video>(connection);
                    video->compete(writer);
                    video->configure(preferences);
                }
                video->update(connection, *layout, notify);
                announce();
                if (!sound) {
                    rtc::Description::Audio audio("sound", rtc::Description::Direction::SendRecv);
                    audio.addOpusCodec(111);
                    audio.addSSRC(200, "sound", "sound", "sound");
                    sound = connection.addTrack(audio);
                    sound->onAvailable(notify);
                }
                connection.setLocalDescription(rtc::Description::Type::Offer);
                bool audio_ready = continuing;
                auto progress = [&] {
                    forward_input();
                    if (!continuing)
                        return;
                    channels.receive_microphone(*sound);
                    channels.resume_audio();
                    audio_ready |= channels.take_media_ready();
                    if (audio_ready)
                        audio_ready = stream.media([&](auto frame) { channels.send_audio(frame); }, forward_input, true);
                    channels.flush();
                };
                auto remote = stream.negotiate(description(), progress);
                rtc::Description answer(remote, rtc::Description::Type::Answer);
                connection.setRemoteDescription(answer);
                channels.negotiate_audio(sound, answer);
                until = Clock::now() + 10s;
                while (!video->open()) {
                    progress();
                    if (channels.closed() || Clock::now() >= until)
                        throw std::runtime_error("video track did not open");
                    wake->wait(std::min(until, Clock::now() + 1ms));
                }
                read_media = true;
            }
        }
        follow_layouts();
        work |= forward_input();
        if (auto clipboard = data->get("clipboard"); clipboard && clipboard->isOpen())
            work |= channels.clipboard(*clipboard);
        if (auto files = data->get("files"); files && files->isOpen())
            work |= channels.files(*files);
        if (presence && channels.receive_presence(*presence))
            work = true;
        auto next = Clock::time_point::max();
        if (video) {
            if (channels.receive_microphone(*sound))
                work = true;
            const bool writable = wake->take_writable();
            if (writable)
                channels.resume_audio();
            read_media |= channels.take_media_ready();
            if (read_media) {
                read_media = stream.media([&](ipc::Frame frame) {
                    // The service can report a new stream while this record
                    // was read, and the record can be its first keyframe.
                    follow_layouts();
                    if (frame.kind == ipc::Kind::Video)
                        video->enqueue(frame.display, frame.data, frame.capture_us, frame.keyframe,
                                       frame.stream_id);
                    else
                        channels.send_audio(frame);
                }, forward_input);
                work |= read_media;
            }
            video->feedback([&](auto... fields) {
                if (!stream.video_feedback(fields...))
                    throw std::runtime_error("video subscription ended");
            });
            next = video->send(writable);
            if (auto resume = video->capture.resume_at())
                next = std::min(next, *resume);
            next = std::min(next, Clock::now() + 10ms);
        } else {
            next = channels.no_video(Clock::now());
        }
        work |= channels.flush();
        if (!work && Clock::now() < next)
            wake->wait(std::min(next, Clock::now() + 50ms));
    }
}
} // namespace arc::direct
