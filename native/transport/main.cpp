// SPDX-License-Identifier: MPL-2.0
#include "diagnostic.hpp"
#include "host_channels.hpp"
#include "ice.hpp"
#include "video.hpp"
#include "worker_process.hpp"
#include "worker_settings.hpp"
#include <iostream>

namespace arc::direct {
namespace pb = desktoparc::v1;
using namespace std::chrono_literals;
using Data = std::shared_ptr<rtc::DataChannel>;

struct Channels {
    std::mutex mutex;
    std::map<std::string, Data> open;

    void add(Data channel, std::shared_ptr<SessionWake> wake) {
        auto notify = [wake] { wake->notify(); };
        channel->onAvailable(notify);
        channel->onClosed(notify);
        channel->onOpen(notify);
        channel->onBufferedAmountLow(notify);
        std::lock_guard lock(mutex);
        if (!open.emplace(channel->label(), channel).second)
            wake->fail(std::make_exception_ptr(std::invalid_argument("duplicate channel")));
        notify();
    }
    Data get(const std::string &name) {
        std::lock_guard lock(mutex);
        auto it = open.find(name);
        return it == open.end() ? nullptr : it->second;
    }
};

void session(TransportSocket &stream, ice::Ports ports) {
    auto wake = std::make_shared<SessionWake>();
    auto notify = [wake] { wake->notify(); };
    auto data = std::make_shared<Channels>();
    HostChannels channels(stream, wake);
    ice::Options settings{ice::Policy::DirectOnly, ports, {}, {}};
    auto config = settings.configuration();
    config.pacedWritable = [wake] { wake->signal_writable(); };
    rtc::PeerConnection connection(config);
    connection.onDataChannel([data, wake](auto channel) { data->add(channel, wake); });
    connection.onGatheringStateChange([notify](auto) { notify(); });
    connection.onStateChange([notify](auto) { notify(); });
    connection.setRemoteDescription(rtc::Description(std::string(stream.offer()), rtc::Description::Type::Offer));
    connection.setLocalDescription(rtc::Description::Type::Answer);
    auto until = Clock::now() + 10s;
    auto wait = [&] {
        if (channels.closed() || Clock::now() >= until || !wake->wait(until))
            throw std::runtime_error("RTC setup ended");
    };
    while (connection.gatheringState() != rtc::PeerConnection::GatheringState::Complete)
        wait();
    stream.answer(std::string(connection.localDescription().value()));
    Data control;
    while (!(control = data->get("control")) || !control->isOpen())
        wait();

    std::unique_ptr<Video> video;
    pb::StreamSettings preferences;
    std::shared_ptr<rtc::Track> sound;
    auto forward_input = [&] {
        bool received = false;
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
    auto apply_layouts = [&]() -> std::optional<pb::DisplayStatus> {
        while (auto layout = channels.take_layout()) {
            if (!video || !video->show(*layout))
                return layout;
        }
        return {};
    };
    bool read_media = false;
    while (!channels.closed() && !control->isClosed()) {
        stream.check_signaling();
        if (connection.state() == rtc::PeerConnection::State::Failed)
            return;
        auto presence = data->get("presence");
        while (channels.flush(*control, presence.get())) {}
        if (channels.closed())
            return;
        bool work = false;
        pb::ControlMessage command;
        const bool restoring = channels.take_reselection().has_value();
        if (auto packet = restoring ? std::nullopt : control->receive()) {
            auto &bytes = std::get<rtc::binary>(*packet);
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
            while (channels.flush(*control, presence.get())) {}
            work = true;
            if (stream.offer_pending()) {
                auto layout = apply_layouts();
                if (!layout)
                    throw std::invalid_argument("missing video layout");
                const bool continuing = bool(video);
                if (!video) {
                    video = std::make_unique<Video>(connection);
                    video->configure(preferences);
                }
                video->update(connection, *layout, notify);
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
                    while (channels.flush(*control, presence.get())) {}
                };
                auto remote = stream.negotiate(std::string(connection.localDescription().value()), progress);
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
        // Includes asynchronous removal and requests that reuse existing MIDs.
        if (apply_layouts())
            throw std::invalid_argument("unnegotiated display track");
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
                    if (frame.kind == ipc::Kind::Video)
                        video->enqueue(frame.display, frame.data, frame.capture_us, frame.keyframe);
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
        }
        if (!work && Clock::now() < next)
            wake->wait(std::min(next, Clock::now() + 50ms));
    }
}
} // namespace arc::direct

int main(int argc, char **argv) try {
    auto channel = arc::ipc::inherited_worker_channel(argc, argv);
    const auto setup = arc::unframe<desktoparc::worker::v1::NetworkSettings>(
        channel->receive(arc::Clock::now() + std::chrono::seconds(5)));
    const auto ports = arc::host::WorkerSettings::decode(setup);
    auto session = [ports](arc::direct::TransportSocket &socket) {
        arc::direct::session(socket, {ports.first, ports.last});
    };
    arc::direct::Transport::run(*channel, session, [](std::exception_ptr failure) {
        try {
            std::rethrow_exception(failure);
        } catch (const std::exception &error) {
            std::cerr << arc::diagnostic(error) << std::endl;
        }
    });
    return 0;
} catch (const std::system_error &error) {
    std::cerr << arc::diagnostic(error) << std::endl;
    return error.code().value();
} catch (const std::exception &error) {
    std::cerr << arc::diagnostic(error) << std::endl;
    return 1;
}
