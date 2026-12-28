// SPDX-License-Identifier: MPL-2.0
// Local transport experiment. No external signaling, encoding or accounts.
#include "channels.hpp"
#include "ice.hpp"
#include "signals.hpp"
#include "video_receiver.hpp"
#include "video_source.hpp"
#include "direct.hpp"
#include "loopback.hpp"
#include "signin.hpp"
#include "clipboard.hpp"
#include "input.hpp"
#include "transfers.hpp"
#include "temp.hpp"
#include "turn.hpp"
#include "session_fixture.hpp"
#include <rtc/rtc.hpp>
#include <algorithm>
#include <chrono>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using desktoparc::v1::ControlMessage;
using rtc::binary;
using rtc::Description;
using rtc::PeerConnection;
using std::byte;
using std::make_shared;

template <class Predicate> void await(const char *stage, Predicate done, std::chrono::seconds timeout = 15s) {
    auto until = std::chrono::steady_clock::now() + timeout;
    while (!done()) {
        if (std::chrono::steady_clock::now() > until)
            throw std::runtime_error(stage);
        std::this_thread::sleep_for(5ms);
    }
}

struct Endpoint {
    PeerConnection &connection;
    arc::identity::Role role;
    arc::identity::Device key;
    arc::direct::Peer remote;
    std::function<std::string(arc::identity::Role, const std::string &)> &exchange;
    bool trickle;
    arc::ice::LocalCandidates outgoing;
    arc::ice::RemoteCandidates incoming{connection};
};
void negotiate(Endpoint &from, Endpoint &to, bool relay, bool add_host = false,
               std::function<void()> beforeAnswer = {}) {
    auto transfer = [relay, add_host](Endpoint &sender, Endpoint &receiver, Description::Type type) {
        auto &a = sender.connection;
        a.setLocalDescription(type);
        if (!sender.trickle)
            await("ICE gathering",
                  [&] { return a.gatheringState() == PeerConnection::GatheringState::Complete; });
        auto description = a.localDescription().value();
        if (sender.trickle)
            description.extractCandidates();
        if (add_host) {
            // Prefer a real loopback UDP listener over the relay in the remote SDP.
            description.addCandidate(
                rtc::Candidate("candidate:probe 1 UDP 2130706431 127.0.0.1 39500 typ host"));
        }
        auto kind = type == Description::Type::Offer ? arc::direct::Kind::Offer : arc::direct::Kind::Answer;
        auto message = arc::direct::sign(sender.key, sender.role, kind, std::string(description));
        message = sender.exchange(sender.role, message);
        receiver.incoming.install(Description(receiver.remote.verify(kind, message), type));
        if (sender.trickle) {
            using namespace arc::wire;
            auto publish = [&](std::optional<std::string> line) {
                if (relay && line && rtc::Candidate(*line).type() != rtc::Candidate::Type::Relayed)
                    throw std::runtime_error("private candidate published");
                auto text = Json{{"type", "candidate"}, {"candidate", line ? Json(*line) : Json(nullptr)}};
                auto forwarded = parse(Link::Direct, sender.exchange(sender.role, text.dump()));
                auto &candidate = forwarded.at("candidate");
                if (candidate.is_null())
                    receiver.incoming.receive(std::nullopt);
                else
                    receiver.incoming.receive(candidate.get_ref<const std::string &>());
            };
            await("trickled ICE candidates", [&] { return sender.outgoing.poll(a, publish); });
        }
    };
    transfer(from, to, Description::Type::Offer);
    if (beforeAnswer)
        beforeAnswer();
    transfer(to, from, Description::Type::Answer);
}

constexpr arc::rtp::VideoRoute route_for(unsigned index) {
    return {100 + index, 96 + index, arc::rtp::VideoRoute::Repair{300 + index, 120 + index}};
}
constexpr std::array video_codecs{arc::rtp::VideoCodec::H264, arc::rtp::VideoCodec::HEVC,
                                  arc::rtp::VideoCodec::AV1};
struct Inbox {
    std::mutex lock;
    std::map<std::string, std::shared_ptr<rtc::DataChannel>> channels;
    std::map<std::string, std::shared_ptr<rtc::Track>> tracks;
    std::map<std::string, binary> messages, frames;
    std::map<std::string, arc::rtp::VideoReceiver> video;
    binary microphone;
    arc::rtp::ArrivalLog arrivals;
};

binary fixture(int index) {
    binary data;
    auto nal = [&](int type) {
        data.insert(data.end(), {byte{0}, byte{0}, byte{0}, byte{1}, byte(type), byte{1}});
        data.insert(data.end(), 4096, byte{0x55});
    };
    switch (index) {
    case 0:
        nal(0x65);
        break;
    case 1:
        nal(0x26);
        nal(0x26);
        break; // Two fragmented HEVC NALs in one unit.
    case 2:
        // A sequence header followed by a fragmented frame OBU.
        data = {byte{0x0a}, byte{1}, byte{0}, byte{0x32}, byte{0x80}, byte{0x20}};
        data.insert(data.end(), 4096, byte{0x55});
        break;
    case 3:
        data = {byte{0xf8}, byte{0xff}, byte{0xfe}};
        break;
    }
    return data;
}

using DataChannel = std::shared_ptr<rtc::DataChannel>;
template <class Message, class Events>
std::vector<binary> exchange(const DataChannel &tx, const DataChannel &rx, const Events &actions) {
    struct Mailbox {
        std::mutex lock;
        std::vector<binary> messages;
    };
    auto mailbox = make_shared<Mailbox>();
    rx->onMessage([mailbox](rtc::message_variant message) {
        std::lock_guard guard(mailbox->lock);
        mailbox->messages.push_back(std::get<binary>(std::move(message)));
    });
    size_t count = 0;
    for (auto &action : actions)
        if (auto m = std::get_if<Message>(&action)) {
            tx->sendBuffer(m->SerializeAsString());
            ++count;
        }
    await("data channel", [&] {
        std::lock_guard guard(mailbox->lock);
        return mailbox->messages.size() == count;
    });

    std::lock_guard guard(mailbox->lock);
    return std::move(mailbox->messages);
}
std::vector<ControlMessage> control(const DataChannel &from, const DataChannel &to,
                                    const arc::host::Actions &actions) {
    std::vector<ControlMessage> messages;
    for (auto &packet : exchange<ControlMessage>(from, to, actions)) {
        ControlMessage message;
        if (!message.ParseFromArray(packet.data(), int(packet.size())))
            throw std::runtime_error("control protobuf");
        messages.push_back(std::move(message));
    }
    return messages;
}
namespace {
struct TransferPeer {
    arc::test::Temp temp;
    arc::files::Transfers files{arc::files::Policy{temp.root / "in"}};
    arc::clipboard::Sync clip{{true, true}};
    arc::ChannelWriter &writer;
    arc::TransferPump pump{writer, files, clip};
    DataChannel file_channel, clip_channel, control;
    std::string file_data, clip_data;
    unsigned finished = 0;
    bool paste = false, delivered = false, queued = false;
    bool pressure = false;

    TransferPeer(arc::ChannelWriter &out, const arc::Channels &streams, bool large, char tag)
        : writer(out),
          file_data((large ? arc::files::window + arc::files::ack_interval : arc::files::chunk_size) + 37,
                    tag),
          clip_data((large ? 2 * arc::ChannelWriter::capacity : arc::clipboard::chunk_size) + 7, tag) {
        auto channel = [&](std::string_view label) {
            auto stream = *std::ranges::find_if(streams, [&](auto &s) { return s->label() == label; });
            stream->resetCallbacks();
            return stream;
        };
        file_channel = channel("files");
        clip_channel = channel("clipboard");
        control = channel("control");
        file_data[23] = clip_data[3] = 0;
        auto source = temp.root / "message.bin";
        std::ofstream(source, std::ios::binary) << file_data;
        observe(pump.stage(files.send({source})));
        observe(pump.pump(arc::Clock::now()));
        pump.stage(clip.changed({{{arc::clipboard::text, clip_data}}}));
        observe(pump.pump(arc::Clock::now()));
    }
    void observe(arc::files::Events events) {
        for (auto &event : events) {
            if (auto *e = std::get_if<arc::files::Failed>(&event))
                throw std::runtime_error(e->message);
            finished += std::holds_alternative<arc::files::Finished>(event);
        }
    }
    void step(const TransferPeer &other, bool large) {
        const auto now = arc::Clock::now();
        observe(pump.pump(now));
        if (pump.ready()) {
            if (auto data = file_channel->receive()) {
                auto &bytes = std::get<binary>(*data);
                observe(
                    pump.stage(files.receive({reinterpret_cast<const char *>(bytes.data()), bytes.size()})));
                observe(pump.pump(now));
            }
        }
        if (pump.ready()) {
            if (auto data = clip_channel->receive()) {
                auto &bytes = std::get<binary>(*data);
                arc::clipboard::Message message;
                if (!message.ParseFromArray(bytes.data(), int(bytes.size())))
                    throw std::runtime_error("clipboard parse");
                for (auto &action : pump.stage(clip.receive(message))) {
                    if (auto *ready = std::get_if<arc::clipboard::FormatReady>(&action)) {
                        if (paste || ready->data != other.clip_data)
                            throw std::runtime_error("clipboard payload");
                        paste = true;
                    }
                }
                observe(pump.pump(now));
            }
        }
        if (writer.bulk_room() < arc::files::chunk_size + 256)
            pressure = true;
        if (large && pressure && !queued) {
            if (writer.submit("control", "during", now) != arc::Admission::Accepted)
                throw std::runtime_error("no room for control");
            queued = true;
        }
        if (auto data = control->receive()) {
            auto &bytes = std::get<binary>(*data);
            if (delivered || finished >= 2 ||
                std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()) != "during")
                throw std::runtime_error("late or duplicate control");
            delivered = true;
        }
        if (writer.backlog() > arc::ChannelWriter::capacity)
            throw std::runtime_error("transfer exceeded channel budget");
        writer.flush(arc::Clock::now());
    }
    bool done(bool large) const {
        return finished == 2 && paste && pump.ready() && !writer.backlog() &&
               (!large || (queued && delivered));
    }
};
void exchange_bulk(PeerConnection &host, arc::ChannelWriter &writer, const arc::Channels &local, const arc::Channels &remote,
                   bool large) {
    arc::ChannelWriter reverse(host, remote);
    TransferPeer a(writer, local, large, 'a'), b(reverse, remote, large, 'b');
    await(
        "concurrent file and clipboard transfers",
        [&] {
            a.step(b, large);
            b.step(a, large);
            return a.done(large) && b.done(large);
        },
        30s);
    if (arc::test::read(a.temp.root / "in/message.bin") != b.file_data ||
        arc::test::read(b.temp.root / "in/message.bin") != a.file_data)
        throw std::runtime_error("file contents");
    if (large)
        std::cout << "Sustained simultaneous transfers and mid-transfer control passed in both directions"
                  << std::endl;
}
} // namespace

void addresses() {
    using Type = rtc::IceServer::RelayType;
    using arc::IceAddress;
    if (IceAddress::parse("stun:turn.example.com") != IceAddress{"turn.example.com", 3478, {}} ||
        IceAddress::parse("stun:198.51.100.7:19302") != IceAddress{"198.51.100.7", 19302, {}} ||
        IceAddress::parse("turn:turn.example.com:3478?transport=udp") !=
            IceAddress{"turn.example.com", 3478, Type::TurnUdp} ||
        IceAddress::parse("turn:turn.example.com?transport=tcp") !=
            IceAddress{"turn.example.com", 3478, Type::TurnTcp} ||
        IceAddress::parse("turns:turn.example.com:443?transport=tcp") !=
            IceAddress{"turn.example.com", 443, Type::TurnTls} ||
        IceAddress::parse("turns:turn.example.com") != IceAddress{"turn.example.com", 5349, Type::TurnTls} ||
        IceAddress::parse("turn:[2001:db8::7]:3478") != IceAddress{"2001:db8::7", 3478, Type::TurnUdp})
        throw std::runtime_error("ICE server URL");
    auto basic = arc::http_proxy("http://ann%40example.com:p%3Ass@[2001:db8::1]");
    auto plain = arc::http_proxy("http://proxy.example.com:8080");
    if (basic.hostname != "2001:db8::1" || basic.port != 80 || basic.username != "ann@example.com" ||
        basic.password != "p:ss" || plain.hostname != "proxy.example.com" || plain.port != 8080 ||
        plain.username)
        throw std::runtime_error("proxy URL");
    for (auto invalid : {"turn.example.com", "stun:", "stun:host?transport=udp", "turns:host?transport=udp",
                         "turn:[2001:db8::7", "turn:host:port", "http://host", "turn:host:65536"}) {
        try {
            IceAddress::parse(invalid);
        } catch (const std::invalid_argument &) {
            continue;
        }
        throw std::runtime_error("invalid ICE address accepted");
    }
    for (auto invalid : {"socks5://proxy.example.com:1080", "proxy.example.com:8080", "http://test%7@host",
                         "http://host:80/path"}) {
        try {
            arc::http_proxy(invalid);
        } catch (const std::invalid_argument &) {
            continue;
        }
        throw std::runtime_error("invalid proxy accepted");
    }
}
void exercise_session(std::string mode, VideoSamples *samples, const BrokerSignals *broker) {
    rtc::InitLogger(rtc::LogLevel::Warning);
    arc::configure_sctp();
    auto a = make_shared<arc::StreamStats>(), b = make_shared<arc::StreamStats>();
    auto setup = [&](auto counts, arc::ice::Ports ports) {
        using namespace arc::ice;
        // A local fixture must not advertise or send checks to external interfaces.
        Options c{mode.empty() ? (broker ? Policy::Automatic : Policy::DirectOnly) : Policy::RelayOnly,
                  ports, "127.0.0.1", {}};
        if (!mode.empty()) {
            auto address = arc::IceAddress::parse(mode.ends_with("tls") ? "turns:127.0.0.1:39479"
                                                  : mode == "udp" ? "turn:127.0.0.1:39478"
                                                                  : "turn:127.0.0.1:39478?transport=tcp");
            arc::RelayEndpoint endpoint{address.host,
                                        address.port,
                                        "user",
                                        mode == "bad-turn-tls" ? "invalid" : "testpw",
                                        address.relay.value(),
                                        {},
                                        mode == "untrusted-tls" ? "" : "cert.pem"};
            if (mode.starts_with("proxy-"))
                endpoint.proxy =
                    arc::http_proxy(mode == "proxy-bad-tls" ? "http://lab:incorrect@127.0.0.1:39480"
                                                            : "http://lab:example@127.0.0.1:39480");
            c.servers.push_back(endpoint.configure(counts));
        }
        return c.configuration();
    };
    PeerConnection client(setup(a, arc::ice::ephemeral)), host(setup(b, arc::ice::host_ports));
    auto feedback_queue = make_shared<arc::rtp::FeedbackInbox>();
    host.setMediaHandler(feedback_queue);
    if (mode == "bad-turn-tls") {
        auto channel = client.createDataChannel("control");
        client.setLocalDescription(Description::Type::Offer);
        await("TURN authentication",
              [&] { return client.gatheringState() == PeerConnection::GatheringState::Complete; });
        if (!a->written || !a->received || a->failed || !client.localDescription()->candidates().empty() ||
            channel->isOpen())
            throw std::runtime_error("TURN authentication rejection not established");
        std::cout << "rejected " << mode << std::endl;
        return;
    }
    if (mode == "untrusted-tls" || mode == "proxy-bad-tls") {
        auto channel = client.createDataChannel("control");
        client.setLocalDescription(Description::Type::Offer);
        await("negative stream failure", [&] { return a->failed.load(); });
        if (a->written.load() != 0 || channel->isOpen())
            throw std::runtime_error("untrusted stream accepted");
        std::cout << "rejected " << mode << std::endl;
        return;
    }
    auto inbox = make_shared<Inbox>();
    std::weak_ptr<Inbox> weak = inbox;

    host.onDataChannel([weak](auto channel) {
        auto box = weak.lock();
        if (!box)
            return;
        auto name = channel->label();
        channel->onMessage([weak, name](rtc::message_variant message) {
            if (auto box = weak.lock()) {
                std::lock_guard guard(box->lock);
                box->messages.emplace(name, std::get<binary>(std::move(message)));
            }
        });
        std::lock_guard guard(box->lock);
        box->channels.emplace(name, channel);
    });
    client.onTrack([weak](auto track) {
        auto box = weak.lock();
        if (!box)
            return;
        auto mid = track->mid();
        if (mid == "sound") {
            auto desc = track->description();
            desc.clearSSRCs();
            desc.addSSRC(201, "microphone", "microphone", "microphone");
            track->setDescription(desc);
            auto audio = make_shared<rtc::OpusRtpPacketizer>(
                make_shared<rtc::RtpPacketizationConfig>(201, "sound", 111, 48000));
            audio->addToChain(make_shared<rtc::OpusRtpDepacketizer>());
            track->setMediaHandler(audio);
            track->onFrame([weak, mid](binary frame, rtc::FrameInfo) {
                if (auto box = weak.lock()) {
                    std::lock_guard guard(box->lock);
                    box->frames.emplace(mid, std::move(frame));
                }
            });
        } else {
            using namespace arc::rtp;
            auto id = mid == "v0" ? 0u : mid == "v1" ? 1u : 2u;
            auto codec = video_codecs.at(id);
            {
                std::lock_guard guard(box->lock);
                box->video.try_emplace(mid, route_for(id), codec, 999 + id, box->arrivals, arc::Clock::now(),
                    [weak, mid](binary packet) {
                        if (auto current = weak.lock())
                            current->tracks.at(mid)->send(std::move(packet));
                    },
                    [weak, mid](Frame frame) {
                        if (auto current = weak.lock())
                            current->frames.emplace(mid, std::move(frame.data));
                    });
            }
            track->onMessage([weak, mid](rtc::message_variant message) {
                if (auto box = weak.lock()) {
                    auto now = arc::Clock::now();
                    const auto &bytes = std::get<binary>(message);
                    std::lock_guard guard(box->lock);
                    auto &video = box->video.at(mid);
                    if (bytes.size() >= 2 && unsigned(bytes[1]) >= 192 && unsigned(bytes[1]) <= 223)
                        video.control(bytes, now);
                    else if (auto p = Packet::parse(bytes))
                        video.receive(*p, now);
                }
            });
        }
        std::lock_guard guard(box->lock);
        box->tracks.emplace(mid, track);
    });

    auto channels = arc::open_channels(client);
    using namespace arc::identity;
    auto hostKey = broker ? broker->host : Device::generate();
    auto clientKey = broker ? broker->client : Device::generate();
    auto hostPublic = broker ? broker->directory_host : hostKey.public_key();
    auto clientPublic = broker ? broker->incoming_client : clientKey.public_key();
    std::optional<arc::test::Loopback> direct;
    std::function<std::string(Role, const std::string &)> route;
    if (broker)
        route = broker->exchange;
    else if (mode.empty()) {
        direct.emplace(hostKey, hostPublic.fingerprint());
        hostPublic = direct->client->host_key();
        route = [&](Role role, const std::string &text) {
            auto &from = role == Role::Client ? direct->client : direct->host;
            auto &to = role == Role::Client ? direct->host : direct->client;
            from->send(text);
            return to->receive();
        };
    } else {
        // Keep relay captures limited to the media and data paths.
        route = [](Role, const std::string &text) { return text; };
    }
    auto greeting = route(Role::Client, arc::direct::hello(clientKey, "Client"));
    Endpoint clientSide{client, Role::Client, clientKey, arc::direct::Peer::host(hostPublic), route,
                        broker || !mode.empty()};
    Endpoint hostSide{host, Role::Host, hostKey,
                      arc::direct::Peer::accept(greeting, Role::Client, clientPublic.fingerprint()), route, true};
    negotiate(clientSide, hostSide, !mode.empty(), mode == "remote-tls");
    await("channel open", [&] {
        std::lock_guard guard(inbox->lock);
        return inbox->channels.size() == channels.size() &&
               std::ranges::all_of(channels, [](auto &c) { return c->isOpen(); });
    });
    ControlMessage hello;
    hello.mutable_hello()->set_protocol_major(arc::protocol_major);
    hello.mutable_hello()->set_device_name("C++ probe");
    auto control_tx = *std::ranges::find_if(channels, [](auto &c) { return c->label() == "control"; });
    auto control_rx = inbox->channels.at("control");
    arc::host::Access access([](auto user, auto password) -> arc::host::Account {
        if (user != "fixture" || password != "test-only-password")
            throw std::runtime_error("incorrect test credentials");
        return {"Test", desktoparc::v1::ROLE_CONTROLLER};
    });
    desktoparc::v1::Hello hostHello;
    hostHello.set_device_name(broker ? "Test Host" : "Host");
    hostHello.set_gamepad_input(true);
    auto method =
        broker ? desktoparc::v1::SIGN_IN_METHOD_HOST_ACCOUNT : desktoparc::v1::SIGN_IN_METHOD_PAIRED_DEVICE;
    hostHello.add_sign_in_methods(method);
    auto hostId = hostKey.public_key().fingerprint();
    if (!broker)
        access.pair(clientKey.public_key().fingerprint(),
                    {{"Test", desktoparc::v1::ROLE_CONTROLLER}, "C++ probe", 1234});
    arc::host::Session session(access, hostHello, {}, hostId, clientPublic, std::nullopt);
    arc::host::Context context{std::chrono::steady_clock::now(), 1234};
    auto received = control(control_tx, control_rx, {hello});
    auto response = control(control_rx, control_tx, session.handle(received.at(0), context));
    auto nonce = response.at(1).sign_in_challenge().challenge();
    auto &welcome = response.at(0).hello();
    if (welcome.device_name() != hostHello.device_name() || nonce.size() != 32 ||
        welcome.sign_in_methods_size() != 1 || welcome.sign_in_methods(0) != method ||
        hostPublic.fingerprint() != hostId)
        throw std::runtime_error("host challenge");
    ControlMessage login;
    if (broker) {
        auto credentials = login.mutable_sign_in()->mutable_host_account();
        credentials->set_user_name("fixture");
        credentials->set_password("test-only-password");
    } else {
        login.mutable_sign_in()->mutable_paired_device()->set_signature(
            clientKey.sign_der(Proof::challenge(hostId, nonce)));
    }
    received = control(control_tx, control_rx, {login});
    response = control(control_rx, control_tx, session.handle(received.at(0), context));
    if (!response.at(0).sign_in_result().success() || !response.at(1).input_ownership().owns_input() ||
        !session.controls())
        throw std::runtime_error("sign-in failed");
    std::cout << (broker ? "Host account" : "Paired") << " sign-in and input ownership passed" << std::endl;
    arc::client::InputEncoder encoder;
    arc::client::Gamepads pads;
    pads.connect({});
    pads.set_active(true);
    desktoparc::v1::GamepadState state;
    state.set_buttons(12);
    std::map<std::string, std::string> payloads;
    for (auto &c : channels)
        payloads.emplace(c->label(), c->label());
    payloads.erase("control");
    for (auto message :
         {encoder.key(0xe0, true), encoder.pointer({1, 100, 200}),
          encoder.pen({{2, 11, 12}, 1024, 180, -5, 9, true, false, false}), pads.update(state).value()})
        payloads.at(std::string(message.channel.label)) = std::move(message.data);
    arc::ChannelWriter writer(client, channels);
    for (auto &[label, bytes] : payloads)
        if (writer.submit(label, bytes, arc::Clock::now()) != arc::Admission::Accepted)
            throw std::runtime_error("unexpected backpressure");
    writer.flush(arc::Clock::now());
    await("channel delivery", [&] {
        writer.flush(arc::Clock::now());
        std::lock_guard guard(inbox->lock);
        return inbox->messages.size() == payloads.size();
    });
    {
        std::lock_guard guard(inbox->lock);
        for (auto &c : channels) {
            auto name = c->label();
            auto sent = c->reliability(), received = inbox->channels.at(name)->reliability();
            if (sent.unordered != received.unordered || sent.maxRetransmits != received.maxRetransmits)
                throw std::runtime_error("delivery settings for " + name);
            if (name == "control")
                continue;
            auto &data = inbox->messages.at(name);
            std::string bytes(reinterpret_cast<const char *>(data.data()), data.size());
            if (bytes != payloads.at(name))
                throw std::runtime_error(name);
        }
    }
    std::cout << "10 channels and protobuf Hello passed" << std::endl;

    arc::Channels remote;
    for (size_t i = 0; i < channels.size(); ++i)
        remote[i] = inbox->channels.at(channels[i]->label());
    exchange_bulk(host, writer, channels, remote, mode.empty() && !broker && !samples);
    std::cout << "Bidirectional clipboard passed" << std::endl;
    std::cout << "Bidirectional file transfer passed" << std::endl;
    std::vector<std::shared_ptr<rtc::Track>> tracks;
    arc::rtp::Pacer pacer;
    std::vector<arc::rtp::VideoSource> sources;
    for (int i = 0; i < 3; ++i) {
        auto mid = "v" + std::to_string(i);
        Description::Video video(mid);
        int pt = 96 + i;
        if (i == 0)
            video.addH264Codec(pt);
        if (i == 1)
            video.addH265Codec(pt);
        if (i == 2)
            video.addAV1Codec(pt);
        auto source = route_for(i);
        video.addSSRC(source.primary, mid, mid, mid);
        video.addRtxCodec(source.rtx->pt, source.pt, 90000);
        video.addRtxSSRC(source.primary, source.rtx->ssrc, mid);
        video.addExtMap({3, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"});
        video.rtpMap(pt)->addFeedback("transport-cc");
        tracks.push_back(host.addTrack(video));
        sources.emplace_back(pacer, source, video_codecs.at(i), mid);
    }
    Description::Audio audio("sound", Description::Direction::SendRecv);
    audio.addOpusCodec(111);
    audio.addSSRC(200, "sound", "sound", "sound");
    auto sound = host.addTrack(audio);
    auto audioPackets = make_shared<rtc::OpusRtpPacketizer>(
        make_shared<rtc::RtpPacketizationConfig>(200, "sound", 111, 48000));
    audioPackets->addToChain(make_shared<rtc::OpusRtpDepacketizer>());
    sound->setMediaHandler(audioPackets);
    sound->onFrame([weak](binary frame, rtc::FrameInfo) {
        if (auto current = weak.lock()) {
            std::lock_guard guard(current->lock);
            current->microphone = std::move(frame);
        }
    });
    tracks.push_back(sound);
    negotiate(hostSide, clientSide, !mode.empty(), false, [&] {
        await("incoming tracks", [&] {
            std::lock_guard guard(inbox->lock);
            return inbox->tracks.size() == tracks.size();
        });
    });
    await("media renegotiation", [&] {
        std::lock_guard guard(inbox->lock);
        return inbox->tracks.size() == tracks.size() &&
               std::ranges::all_of(tracks, [](auto &t) { return t->isOpen(); });
    });
    auto sample = [&](int i) { return samples && i < 3 ? samples->frames.at(i) : fixture(i); };
    for (unsigned i = 0; i < 3; ++i) {
        auto source = route_for(i);
        if (tracks[i]->description().getRtxPayloadType(source.pt) != int(source.rtx->pt))
            throw std::runtime_error("RTX missing in negotiated video");
        sources.at(i).enqueue(sample(i), 9000u, true);
    }
    sound->sendFrame(sample(3), rtc::FrameInfo(9000u));
    inbox->tracks.at("sound")->sendFrame(fixture(3), rtc::FrameInfo(1000u));
    // Withhold one interior fragment on each display, plus the first
    // HEVC repair. The peer must ask for the missing packet over SRTCP.
    const bool inject_loss = mode.empty() && !broker && !samples;
    std::array<unsigned, 3> originals{}, repairs{};
    unsigned reports = 0;
    auto started = arc::Clock::now();
    bool diagnosed = false;
    await("video and audio delivery", [&] {
        using namespace arc::rtp;
        for (auto &datagram : feedback_queue->take()) {
            if (rtcp_kind(datagram.packet) == 0x8fcd) {
                pacer.feedback_log.update(datagram.packet, datagram.arrival);
                ++reports;
            } else if (pacer.nack(datagram.packet, datagram.arrival, 100ms))
                throw std::runtime_error("a repair costs more than the picture");
        }
        while (pacer.ready(arc::Clock::now())) {
            auto item = pacer.take(arc::Clock::now());
            if (!item)
                continue;
            auto [source, bytes] = std::move(*item);
            auto id = source - 100;
            if (get32(bytes, 8) == source) {
                if (++originals.at(id) == 2 && inject_loss)
                    continue;
            } else if (++repairs.at(id) == 1 && inject_loss && id == 1)
                continue;
            if (!tracks.at(id)->send(std::move(bytes)))
                throw std::runtime_error("video packet write");
        }
        std::lock_guard guard(inbox->lock);
        for (auto &[mid, video] : inbox->video)
            video.poll(arc::Clock::now());
        if (inbox->arrivals.size())
            inbox->tracks.at("v0")->send(inbox->arrivals.report(100));
        if (!diagnosed && arc::Clock::now() - started > 1s) {
            diagnosed = true;
            std::cerr << "TWCC reports " << reports << " frames " << inbox->frames.size();
            for (unsigned i = 0; i < 3; i++) {
                auto mid = tracks[i]->mid();
                std::cerr << " " << mid << " original " << originals[i] << " repairs " << repairs[i]
                          << " received " << inbox->video.at(mid).repairs() << " pending "
                          << inbox->video.at(mid).pending() << " decoded " << inbox->frames.contains(mid);
            }
            std::cerr << std::endl;
        }
        return inbox->frames.size() == tracks.size() && reports;
    });
    if (inject_loss) {
        std::lock_guard guard(inbox->lock);
        if (repairs[1] < 2 ||
            std::ranges::any_of(inbox->video, [](const auto &entry) { return !entry.second.repairs(); }))
            throw std::runtime_error("missing RTX for a video track");
        std::cout << "Three-display RTP repair, HEVC retry and shared feedback passed" << std::endl;
    }
    await("microphone delivery", [&] {
        std::lock_guard guard(inbox->lock);
        return inbox->microphone == fixture(3);
    });
    {
        std::lock_guard guard(inbox->lock);
        for (int i = 0; i < 4; ++i) {
            auto mid = tracks[i]->mid();
            if (inbox->frames.at(mid) != sample(i))
                throw std::runtime_error("frame bytes " + mid);
            if (samples && i < 3)
                samples->frames.at(i) = std::move(inbox->frames.at(mid));
        }
    }
    std::cout << "Renegotiation and H.264, HEVC, AV1, Opus payloads passed\n";
    if (!mode.empty()) {
        for (auto *pc : {&client, &host}) {
            rtc::Candidate local, remote;
            if (!pc->getSelectedCandidatePair(&local, &remote) ||
                local.type() != rtc::Candidate::Type::Relayed ||
                remote.type() != rtc::Candidate::Type::Relayed)
                throw std::runtime_error("relay bypass");
            std::cout << mode << " " << std::string(local) << " -> " << std::string(remote) << std::endl;
        }
        if (mode != "udp")
            for (auto stats : {a, b}) {
                std::cout << "stream messages written=" << stats->written << " received=" << stats->received
                          << " max_delay_us=" << stats->max_delay_us << " dropped=" << stats->dropped
                          << std::endl;
                if (!stats->written || !stats->received || stats->dropped || stats->failed)
                    throw std::runtime_error("stream did not carry session");
            }
        if (mode == "proxy-blackhole-tls") {
            std::cout << "pause proxy" << std::endl;
            await("ICE consent timeout", [&] { return !channels.front()->isOpen(); }, 55s);
            std::cout << "ICE consent expired" << std::endl;
        }
        if (mode == "proxy-cut-tls") {
            std::cout << "disconnect proxy" << std::endl;
            await("stream closed", [&] { return a->failed && b->failed; });
            await("ICE failed", [&] { return !channels.front()->isOpen(); });
            std::cout << "ICE terminated" << std::endl;
        }
    }
    session.finish(std::chrono::steady_clock::now());
    client.close();
    host.close();
}
