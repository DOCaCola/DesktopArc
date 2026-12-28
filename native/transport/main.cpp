// SPDX-License-Identifier: MPL-2.0
#include "diagnostic.hpp"
#include "host_channels.hpp"
#include "ice.hpp"
#include "keyframe.hpp"
#include "reports.hpp"
#include "video_source.hpp"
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

struct Video {
    const uint32_t primary;
    rtp::Pacer pacer;
    SendBudget capture{pacer.feedback_log.kbps, Clock::now()};
    std::optional<std::chrono::milliseconds> initial_rtt;
    rtp::Reports reports{primary};
    rtp::KeyframeRequests keyframes{primary};
    std::shared_ptr<rtc::Track> track;
    std::unique_ptr<rtp::VideoSource> source;
    uint32_t rate = 0;
    bool paused = false;
    bool blocked = false;
    Clock::time_point next_report = Clock::now();

    Video(rtc::PeerConnection &connection, const pb::StreamedDisplay &display, uint32_t ssrc)
        : primary(ssrc) {
        const uint32_t repair = primary + 1;
        if (auto initial = connection.rtt()) {
            initial_rtt = std::max(*initial, 1ms);
            auto now = Clock::now();
            pacer.feedback_log.round_trip(*initial_rtt, now);
            capture.set_rate(pacer.feedback_log.kbps, now);
        }
        rtc::Description::Video desc(display.mid(), rtc::Description::Direction::SendOnly);
        rtp::VideoCodec codec;
        switch (display.codec()) {
        case pb::CODEC_AV1:
            desc.addAV1Codec(96);
            codec = rtp::VideoCodec::AV1;
            break;
        case pb::CODEC_HEVC:
            desc.addH265Codec(96);
            codec = rtp::VideoCodec::HEVC;
            break;
        case pb::CODEC_H264:
            desc.addH264Codec(96);
            codec = rtp::VideoCodec::H264;
            break;
        default:
            throw std::invalid_argument("unknown video codec");
        }
        desc.addSSRC(primary, display.mid(), display.mid(), display.mid());
        desc.addRtxCodec(120, 96, 90000);
        desc.addRtxSSRC(primary, repair, display.mid());
        desc.addExtMap({3, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"});
        desc.rtpMap(96)->addFeedback("transport-cc");
        track = connection.addTrack(desc);
        rtp::VideoRoute route{primary, 96, rtp::VideoRoute::Repair{repair, 120}};
        source = std::make_unique<rtp::VideoSource>(pacer, route, codec, display.mid());
    }
    void enqueue(const ipc::Frame &frame) {
        auto data = std::as_bytes(std::span(frame.data));
        capture.spend(data.size(), Clock::now());
        auto dropped = source->enqueue({data.begin(), data.end()}, uint32_t(frame.capture_us * 9 / 100),
                                       frame.keyframe);
        capture.refund(dropped, Clock::now());
    }
    void feedback(TransportSocket &stream, rtp::FeedbackInbox &inbox) {
        bool key = false;
        auto refresh = [&](std::optional<rtp::Pacer::Refresh> request) {
            if (request) {
                capture.refund(request->dropped, Clock::now());
                key = true;
            }
        };
        for (auto &item : inbox.take()) {
            auto kind = rtp::rtcp_kind(item.packet);
            if (kind == 0x8fcd) {
                pacer.feedback_log.update(item.packet, item.arrival);
                capture.set_rate(pacer.feedback_log.kbps, Clock::now());
            } else if (kind == 0x81cd)
                refresh(pacer.nack(item.packet, item.arrival, reports.rtt.value_or(initial_rtt.value_or(100ms))));
            else if (kind == 0x81ce || kind == 0x84ce) {
                if (keyframes.accept(item.packet))
                    refresh(pacer.keyframe_requested(primary));
            } else {
                reports.handle_feedback(item.packet, item.arrival);
            }
        }
        auto now = Clock::now();
        const bool reporting = now >= next_report;
        if (reporting) {
            reports.request_report();
            if (reports.rtt) {
                pacer.feedback_log.round_trip(*reports.rtt, now);
                capture.set_rate(pacer.feedback_log.kbps, now);
            }
            next_report = now + 500ms;
        }
        auto &estimate = pacer.feedback_log;
        const auto kbps = uint32_t(estimate.kbps * (1 - estimate.reserve()));
        bool hold = capture.poll(now) || pacer.stalled(now);
        if (reporting || key || paused != hold || std::abs(double(kbps) - rate) > rate * 0.05) {
            const auto measured = reports.rtt.value_or(initial_rtt.value_or(0ms));
            if (!stream.video_feedback(0, key, kbps, hold, measured, float(estimate.loss.value_or(0))))
                throw std::runtime_error("video subscription ended");
            paused = hold;
            rate = kbps;
        }
    }
    Clock::time_point send(bool writable) {
        auto now = Clock::now();
        if (!writable && (blocked || pacer.waiting_for_socket()))
            return next_report;
        const auto sign = pacer.empty() && capture.poll(now)
                              ? reports.keep_awake(now, pacer.quiet_since())
                              : Clock::time_point::max();
        const bool retry = blocked;
        blocked = !reports.flush(*track, now);
        if (blocked || retry)
            capture.set_blocked(blocked || pacer.waiting_for_socket(), now);
        if (blocked)
            return next_report;
        if (pacer.waiting_for_socket())
            pacer.writable(now);
        auto next = std::min({next_report, pacer.probe(now), sign});
        if (pacer.ready(now)) {
            auto packet = pacer.send(now, [&](uint32_t) -> rtc::Track & { return *track; });
            if (pacer.waiting_for_socket())
                capture.set_blocked(true, Clock::now());
            if (packet && (packet->blocked || packet->dropped)) {
                const auto finished = packet->dropped ? Clock::now() : packet->accepted;
                if (packet->blocked)
                    capture.set_blocked(false, finished);
                if (auto bytes = packet->refund_bytes())
                    capture.refund(bytes, finished);
            }
            if (packet && packet->original && !packet->dropped)
                reports.sent(packet->timestamp, packet->payload, packet->accepted);
        }
        return pacer.empty() ? next : std::min(next, pacer.due());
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
    uint32_t next_source = 1024;
    std::shared_ptr<rtp::FeedbackInbox> feedback;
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
    bool read_media = false;
    while (!channels.closed() && !control->isClosed()) {
        if (connection.state() == rtc::PeerConnection::State::Failed)
            return;
        auto presence = data->get("presence");
        while (channels.flush(*control, presence.get())) {}
        if (channels.closed())
            return;
        bool work = false;
        pb::ControlMessage command;
        if (auto request = channels.take_reselection()) {
            *command.mutable_display_request() = std::move(*request);
        } else if (auto packet = control->receive()) {
            auto &bytes = std::get<rtc::binary>(*packet);
            if (bytes.size() > 65536 || !command.ParseFromArray(bytes.data(), int(bytes.size())) ||
                command.body_case() == pb::ControlMessage::BODY_NOT_SET)
                throw std::invalid_argument("malformed control message");
        }
        if (command.body_case() != pb::ControlMessage::BODY_NOT_SET) {
            channels.forward(command);
            while (channels.flush(*control, presence.get())) {}
            work = true;
            if (stream.offer_pending()) {
                auto layout = channels.take_layout();
                if (!layout || layout->displays_size() != 1)
                    throw std::invalid_argument("expected a single display");
                // A codec replacement starts a new RTP sequence space.
                // Keep the peer, control channel and existing audio track.
                if (video) {
                    auto retired = video->track->description();
                    retired.markRemoved();
                    video->track->setDescription(std::move(retired));
                    video->track->close();
                }
                feedback = std::make_shared<rtp::FeedbackInbox>(next_source, 999, notify);
                connection.setMediaHandler(feedback);
                video = std::make_unique<Video>(connection, layout->displays(0), next_source);
                next_source += 2;
                video->track->onOpen(notify);
                if (!sound) {
                    rtc::Description::Audio audio("sound", rtc::Description::Direction::SendRecv);
                    audio.addOpusCodec(111);
                    audio.addSSRC(200, "sound", "sound", "sound");
                    sound = connection.addTrack(audio);
                    sound->onAvailable(notify);
                }
                connection.setLocalDescription(rtc::Description::Type::Offer);
                rtc::Description answer(stream.negotiate(std::string(connection.localDescription().value())),
                                        rtc::Description::Type::Answer);
                connection.setRemoteDescription(answer);
                channels.negotiate_audio(sound, answer);
                until = Clock::now() + 10s;
                while (!video->track->isOpen())
                    wait();
                read_media = true;
            }
        }
        work |= forward_input();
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
                        video->enqueue(frame);
                    else
                        channels.send_audio(frame);
                }, forward_input);
                work |= read_media;
            }
            video->feedback(stream, *feedback);
            next = video->send(writable);
            if (auto resume = video->capture.resume_at())
                next = std::min(next, *resume);
            next = std::min(next, Clock::now() + 10ms);
        }
        if (!work && Clock::now() < next)
            wake->wait(next);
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
