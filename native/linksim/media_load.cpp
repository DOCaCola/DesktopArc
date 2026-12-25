// SPDX-License-Identifier: MPL-2.0
#include "media_tracks.hpp"
#include "audio_sender.hpp"
#include "media_trace.h"
#include "peer.hpp"
#include "video_source.hpp"
#include <csignal>
#include <filesystem>
#include <iostream>

namespace arc::sim {
void prepare_media(const std::filesystem::path &, unsigned seconds, uint64_t seed, const char *path);
namespace {
using namespace rtp;
namespace pb = desktoparc::v1;
using Track = std::shared_ptr<rtc::Track>;
using Type = rtc::Description::Type;
using Direction = rtc::Description::Direction;
constexpr std::array formats{VideoCodec::H264, VideoCodec::HEVC, VideoCodec::AV1};
constexpr std::array<unsigned, 3> primary{114, 102, 45}, repair{115, 103, 46};

void require(bool ok, const char *reason) {
    if (!ok)
        throw std::runtime_error(reason);
}

Time deadline(int64_t at) {
    auto wait = std::chrono::nanoseconds(at - arc_media_now());
    return Clock::now() + wait;
}

class Signaling {
    SignalLink link;
    rtc::PeerConnection &pc;

  public:
    Signaling(std::string address, bool host, rtc::PeerConnection &pc) : link(address, host), pc(pc) {}
    template <class Ready> void until(Ready ready) {
        auto end = Clock::now() + 20s;
        while (!ready()) {
            require(Clock::now() < end, "negotiation timeout");
            std::this_thread::sleep_for(1ms);
        }
    }
    void publish(Type type) {
        pc.setLocalDescription(type);
        until([&] { return pc.gatheringState() == rtc::PeerConnection::GatheringState::Complete; });
        link.send({{"kind", type == Type::Offer ? "offer" : "answer"},
                   {"sdp", std::string(pc.localDescription().value())}});
    }
    bool candidate(const Json &msg) {
        if (msg.at("kind") != "candidate")
            return false;
        if (!msg.at("candidate").is_null())
            pc.addRemoteCandidate(rtc::Candidate(msg.at("candidate").get<std::string>()));
        return true;
    }
    Json receive(const char *kind) {
        auto end = Clock::now() + 20s;
        while (Clock::now() < end) {
            auto msg = link.read(100);
            if (msg && !candidate(*msg)) {
                require(msg->at("kind") == kind, "unexpected negotiation message");
                return *msg;
            }
        }
        throw std::runtime_error("signaling timeout");
    }
    void accept(const char *kind) {
        pc.setRemoteDescription(
            rtc::Description(receive(kind).at("sdp").get<std::string>(), std::string(kind)));
    }
    int64_t start(bool host) {
        if (host) {
            receive("ready");
            auto origin = arc_media_now() + 750000000;
            link.send({{"kind", "start"}, {"origin", origin}});
            return origin;
        }
        link.send({{"kind", "ready"}});
        auto origin = receive("start").at("origin").get<int64_t>();
        require(arc_media_now() < origin, "missed common start");
        return origin;
    }
};

class Sink final : public client::EncodedSink {
  public:
    bool video(uint32_t display, uint32_t codec, bool key, uint64_t capture_us,
               std::span<const uint8_t> data) override {
        require(display < 3 && codec == display + 1 && key &&
                    arc_media_receive(display, capture_us, data.data(), data.size()),
                "incorrect display, media time or picture");
        return true;
    }
    void loss(uint32_t) override {}
    bool receive(bool, std::span<const uint8_t> data) override {
        require(arc_media_receive(3, 0, data.data(), data.size()), "unexpected host sound packet");
        return true;
    }
};

class Viewer {
    Sink sink;
    std::shared_ptr<SessionWake> wake;
    client::MediaTracks tracks;
    Channels channels;

  public:
    Viewer(rtc::PeerConnection &pc, Signaling &link, std::shared_ptr<SessionWake> session)
        : wake(std::move(session)), tracks(sink, pc, wake), channels(open_channels(pc)) {
        link.publish(Type::Offer);
        link.accept("answer");
        link.accept("offer");
        auto remote = pc.remoteDescription().value();
        pb::DisplayStatus layout;
        layout.set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        for (int i = 0; i < remote.mediaCount(); ++i) {
            auto part = remote.media(i);
            auto media = std::get_if<rtc::Description::Media *>(&part);
            if (media && (*media)->type() == "video") {
                int index = layout.displays_size();
                require(index < 3, "too many video tracks");
                auto d = layout.add_displays();
                d->set_display(index);
                d->set_codec(static_cast<pb::Codec>(index + 1));
                d->set_mid((*media)->mid());
            }
        }
        require(layout.displays_size() == 3, "missing video tracks");
        tracks.update(layout);
        tracks.negotiate(std::move(remote));
        link.publish(Type::Answer);
        link.until([&] {
            tracks.poll();
            return tracks.microphone_ready();
        });
    }
    void write(const arc_media_event &event) {
        arc_media_submit(event.track, event.id);
        tracks.send_microphone({event.data, event.size});
    }
    void service(Time until) {
        auto due = tracks.poll();
        tracks.service_microphone(tracks.microphone_ready());
        require(!tracks.queue_overruns(), "client receive queue overflow");
        if (auto stop = std::min(until, due); Clock::now() < stop)
            wake->wait(stop);
    }
};

class Host {
    std::shared_ptr<Incoming> wire;
    Pacer pacer;
    std::array<Track, 3> video;
    std::array<std::unique_ptr<VideoSource>, 3> sources;
    std::array<Reports, 3> reports{Reports(100), Reports(101), Reports(102)};
    Track audio;
    AudioSender sound{300, "host-sound", 111};
    Time next_report{};
    bool report_blocked = false;
    bool blocked() const { return report_blocked || pacer.waiting_for_socket() || sound.waiting(); }

    void incoming() {
        std::deque<Incoming::Datagram> received;
        {
            std::lock_guard lock(wire->lock);
            received.swap(wire->packets);
        }
        for (auto &item : received) {
            Bytes data = *item.packet;
            if (item.packet->type != rtc::Message::Control) {
                auto p = Packet::parse(data);
                require(p && p->pt == 111 &&
                            arc_media_receive(4, 0, reinterpret_cast<const uint8_t *>(p->payload.data()),
                                              p->payload.size()),
                        "unexpected microphone packet");
                continue;
            }
            while (!data.empty()) {
                require(data.size() >= 4, "truncated control header");
                size_t size = 4 * (get16(data, 2) + 1);
                require(size <= data.size(), "truncated report");
                auto packet = data.first(size);
                data = data.subspan(size);
                if (rtcp_kind(packet) == 0x8fcd)
                    pacer.feedback_log.update(packet, Clock::now());
                else if (rtcp_kind(packet) == 0x81cd)
                    require(!pacer.nack(packet, item.arrival, reports[0].rtt.value_or(100ms)),
                            "repairs for more than a keyframe");
                else {
                    for (unsigned i = 0; i < 3; ++i) {
                        if (reports[i].handle_feedback(packet, item.arrival))
                            break;
                    }
                }
            }
        }
    }

  public:
    Host(rtc::PeerConnection &pc, Signaling &link, std::shared_ptr<Incoming> state)
        : wire(std::move(state)) {
        pc.setMediaHandler(wire);
        pc.onDataChannel([box = wire](auto channel) {
            std::lock_guard lock(box->lock);
            box->channels.push_back(std::move(channel));
        });
        link.accept("offer");
        link.publish(Type::Answer);
        link.until([&] {
            std::lock_guard lock(wire->lock);
            return wire->channels.size() == channels.size() &&
                   std::ranges::all_of(wire->channels, [](auto &channel) { return channel->isOpen(); });
        });
        for (unsigned i = 0; i < 3; ++i) {
            auto name = "display-" + std::to_string(i);
            rtc::Description::Video desc("v" + std::to_string(i), Direction::SendOnly);
            if (i == 0)
                desc.addH264Codec(primary[i],
                                  "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=64001f");
            else if (i == 1)
                desc.addH265Codec(primary[i], "profile-id=1;tier-flag=0;level-id=180");
            else
                desc.addAV1Codec(primary[i]);
            desc.addRtxCodec(repair[i], primary[i], 90000);
            desc.addSSRC(100 + i, name, name, name);
            desc.addRtxSSRC(100 + i, 200 + i, name);
            desc.addExtMap({3, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"});
            desc.rtpMap(primary[i])->addFeedback("transport-cc");
            video[i] = pc.addTrack(desc);
            VideoRoute route{100 + i, primary[i], VideoRoute::Repair{200 + i, repair[i]}};
            sources[i] = std::make_unique<VideoSource>(pacer, route, formats[i], name);
        }
        rtc::Description::Audio sound("sound", Direction::SendRecv);
        sound.addOpusCodec(111);
        sound.addSSRC(300, "host-sound", "host-sound", "host-sound");
        audio = pc.addTrack(sound);
        link.publish(Type::Offer);
        link.accept("answer");
        link.until([&] {
            return audio->isOpen() && std::ranges::all_of(video, [](auto &track) { return track->isOpen(); });
        });
        if (auto rtt = pc.rtt())
            pacer.feedback_log.round_trip(std::max(*rtt, 1ms), Clock::now());
        next_report = Clock::now() + 1s;
    }
    void write(const arc_media_event &event) {
        auto bytes = std::as_bytes(std::span(event.data, event.size));
        binary data(bytes.begin(), bytes.end());
        arc_media_submit(event.track, event.id);
        if (event.track == 3) {
            bool waiting = blocked();
            auto now = Clock::now();
            sound.enqueue(std::move(data), event.id * 480, now);
            if (!waiting)
                sound.flush(*audio, now);
        } else
            // Every fixture is a keyframe. Only the first is sent as one, so
            // that no later picture replaces packets that still wait.
            sources[event.track]->enqueue(std::move(data), event.capture_us * 9 / 100, event.id == 0);
    }
    void service(Time until) {
        incoming();
        auto now = Clock::now();
        if (blocked() && (!wire->wakeup.take_writable() || !sound.flush(*audio, now))) {
            wire->wakeup.wait(until);
            return;
        }
        require(!sound.dropped(), "host audio expired or dropped");
        if (now >= next_report) {
            for (auto &report : reports)
                report.request_report();
            if (reports[0].rtt)
                pacer.feedback_log.round_trip(*reports[0].rtt, now);
            next_report = now + 500ms;
        }
        for (unsigned i = 0; i < reports.size(); ++i) {
            report_blocked = !reports[i].flush(*video[i], now);
            if (report_blocked)
                return;
        }
        if (pacer.waiting_for_socket())
            pacer.writable(now);
        while ((now = Clock::now()) < until && pacer.ready(now)) {
            auto item = pacer.send(now, [&](uint32_t source) -> rtc::Track & {
                return *video.at(source - 100);
            });
            if (item && item->dropped)
                throw std::runtime_error("incomplete media trace after local send drop");
            if (item && item->original)
                reports.at(item->primary - 100).sent(item->timestamp, item->payload, item->accepted);
        }
        auto wake = std::min(next_report, until);
        if (!pacer.empty())
            wake = std::min(wake, pacer.due());
        if (Clock::now() < wake)
            wire->wakeup.wait(wake);
    }
};

void run(auto &endpoint, int64_t origin, const char *output) {
    auto end = arc_media_start(origin) + 1000000000;
    arc_media_event event;
    while (arc_media_next(&event)) {
        while (arc_media_now() < event.due)
            endpoint.service(deadline(event.due));
        endpoint.write(event);
    }
    while (arc_media_now() < end)
        endpoint.service(deadline(end));
    require(arc_media_finish(output), "incomplete media trace");
}

void session(bool host, const char *address, const char *fixture, const char *output) {
    require(arc_media_open(fixture, host), "invalid workload");
    configure_sctp();
    rtc::Configuration config;
    config.disableAutoNegotiation = true;
    config.forceMediaTransport = true;
    config.maxMessageSize = 262144;
    if (std::string_view(address).starts_with("127.0.0.1:"))
        config.bindAddress = "127.0.0.1";
    std::shared_ptr<Incoming> wire;
    std::shared_ptr<SessionWake> wake;
    if (host) {
        wire = std::make_shared<Incoming>();
        Incoming::enable_writes(config, wire);
    } else {
        wake = std::make_shared<SessionWake>();
        config.pacedWritable = [wake] { wake->signal_writable(); };
    }
    rtc::PeerConnection pc(config);
    Signaling link(address, host, pc);
    if (host) {
        Host sender(pc, link, std::move(wire));
        run(sender, link.start(true), output);
    } else {
        Viewer receiver(pc, link, std::move(wake));
        run(receiver, link.start(false), output);
    }
}
} // namespace
} // namespace arc::sim

int main(int argc, char **argv) try {
    using namespace arc::sim;
    std::signal(SIGPIPE, SIG_IGN);
    if (argc == 6 && std::string_view(argv[1]) == "prepare")
        prepare_media(argv[2], std::stoul(argv[3]), std::stoull(argv[4]), argv[5]);
    else if (argc == 5 && (std::string_view(argv[1]) == "host" || std::string_view(argv[1]) == "viewer")) {
        session(std::string_view(argv[1]) == "host", argv[2], argv[3], argv[4]);
        rtc::Cleanup().get();
    } else
        throw std::invalid_argument(
            "expected prepare FIXTURES SECONDS SEED FILE or host|viewer IP:PORT FILE CSV");
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
