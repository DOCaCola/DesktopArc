// SPDX-License-Identifier: MPL-2.0
#include "direct_service.hpp"
#include "direct_transport.hpp"
#include "sessions.hpp"
#include "socket.hpp"
#include "worker_fixture.hpp"
#include "agent_fixture.hpp"
#include <boost/asio/io_context.hpp>
#include <future>
#include <thread>

namespace {
using namespace worker_test;
using namespace arc::direct;
using arc::Clock;
namespace pipe = arc::ipc;

// An independently decodable 32x32 black picture, Annex B H.264 baseline.
// A fixture agent supplies it through the real Windows shared ring.
const std::vector<uint8_t> picture{
    0,0,0,1,0x67,0x42,0xc0,0x0a,0xda,0x25,0xb0,0x11,0,0,3,0,
    1,0,0,3,0,0x32,0x8f,0x12,0x26,0xa0,0,0,0,1,0x68,0xce,
    0x0f,0xc8,0,0,1,0x65,0x88,0x84,0x3a,0x26,0x28,0,9,2,0xc9,0xd7,0x5e};

// Same picture in AV1 for a replacement with no H.264 encoder.
const std::vector<uint8_t> av1{
    0x12,0,0x0a,0x0a,0,0,0,2,0x27,0xfe,0x6d,0x7c,0x80,0x20,0x32,0x0e,
    0x10,0,0xc0,0,0,2,0x80,0,0,2,0xe5,0xd6,0xf7,0x40};

void producer(std::string suffix, DWORD pid, unsigned attempt) {
    auto link = pipe::AgentLink::connect({std::wstring(suffix.begin(), suffix.end())}, pid);
    auto receive = [&] { return arc::unframe<pb::AgentCommand>(link.receive(deadline())); };
    if (attempt == 2) {
        auto release = receive();
        auto &bytes = release.input().records();
        auto up = arc::Input::decode({reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()});
        require(up.kind == arc::Input::KeyUp && up.code == 4);
    }
    if (attempt == 4)
        require(receive().has_start_audio());
    auto command = receive();
    const auto &start = command.start_stream();
    const auto selected = attempt == 4 ? pb::CODEC_AV1 : pb::CODEC_H264;
    require(start.stream_id() == attempt && start.encoder().codec() == selected);
    if (attempt > 1) {
        require(start.encoder().bitrate_kbps() == (attempt == 4 ? 3072 : 3200) && start.encoder().frame_rate_limit() == 47);
        require(receive().has_pause_capture());
    }
    require(link.push({pipe::Kind::Video, 0, true, uint8_t(selected), attempt, attempt, attempt, attempt == 4 ? av1 : picture, attempt})
            == pipe::WriteResult::Written);
    if (attempt == 1) {
        require(receive().set_bitrate().bitrate_kbps() == 3200);
        auto down = receive();
        require(down.input().records().size() == arc::Input::wire_size);
    }
    if (attempt == 4) {
        pb::AudioFormat layout;
        layout.set_channels(2);
        auto bytes = layout.SerializeAsString();
        require(link.push({pipe::Kind::AudioFormat, 0, false, 0, 0, 0, 0, {bytes.begin(), bytes.end()}})
                == pipe::WriteResult::Written);
        std::optional<Clock::time_point> prior;
        Clock::duration longest{};
        unsigned motions = 0;
        for (;;) {
            auto item = receive();
            auto now = Clock::now();
            if (prior)
                longest = std::max(longest, now - *prior);
            prior = now;
            const auto &data = item.input().records();
            auto event = arc::Input::decode({reinterpret_cast<const uint8_t *>(data.data()), data.size()});
            if (event.kind == arc::Input::KeyUp)
                break;
            require(event.kind == arc::Input::PointerMove);
            if (++motions <= 4)
                require(link.push({pipe::Kind::Audio, 0, false, 0, motions, 0, 0, {0xf8, 0xff, 0xfe}})
                        == pipe::WriteResult::Written);
        }
        ipc::Controls timing;
        timing.add_messages("input_events=" + std::to_string(motions + 1) + " longest_gap_us=" +
                            std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(longest).count()));
        link.send(arc::frame(timing), deadline());
        require(motions >= 5 && longest < 200ms);
    }
    // Exit while the track is still owned by the signed-in client.
    require(receive().shutdown());
}

pb::CodecCapability codec(pb::Codec code) {
    pb::CodecCapability value;
    value.set_codec(code);
    value.set_chroma(pb::CHROMA_FORMAT_420);
    value.set_bit_depth(8);
    return value;
}
struct Updates {
    std::mutex mutex;
    std::condition_variable changed;
    unsigned offers = 0, notices = 0, layouts = 0, media = 0, replacements = 0;
    pb::DisplayRequest reselect;
    void receive(TransportSocket::Update event) {
        std::lock_guard lock(mutex);
        if (auto message = std::get_if<pb::ControlMessage>(&event)) {
            offers += message->has_display_offer();
            layouts += message->has_display_status();
            notices += message->error().code() == pb::ERROR_CODE_AGENT_UNAVAILABLE;
        } else if (auto request = std::get_if<pb::DisplayRequest>(&event)) {
            reselect = *request;
            ++replacements;
        } else if (std::holds_alternative<TransportSocket::MediaReady>(event))
            ++media;
        changed.notify_one();
    }
    void wait(unsigned &counter, unsigned expected) {
        std::unique_lock lock(mutex);
        require(changed.wait_for(lock, 5s, [&] { return counter >= expected; }));
    }
};
void client(TransportSocket &socket) {
    auto updates = std::make_shared<Updates>();
    socket.on_session_update([updates](auto event) { updates->receive(std::move(event)); });
    require(socket.offer() == sdp('A'));
    socket.answer(sdp('B'));
    pb::ControlMessage greeting, login, settings, request;
    auto hello = greeting.mutable_hello();
    hello->set_protocol_major(arc::protocol_major);
    hello->set_audio_channels(2);
    *hello->add_codecs() = codec(pb::CODEC_H264);
    *hello->add_codecs() = codec(pb::CODEC_AV1);
    require(socket.control(greeting).size() == 2);
    auto account = login.mutable_sign_in()->mutable_host_account();
    account->set_user_name("owner");
    account->set_password("fixture");
    require(socket.control(login).at(0).sign_in_result().success());
    settings.mutable_stream_settings()->set_frame_rate_limit(47);
    require(socket.control(settings).at(0).error().code() == pb::ERROR_CODE_AGENT_UNAVAILABLE);
    socket.send("waiting");
    updates->wait(updates->offers, 1);
    request.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    const auto initial = socket.control(request).at(0).display_status().displays(0);
    require(initial.codec() == pb::CODEC_H264 && !initial.mid().empty());
    require(socket.negotiate(sdp('B')) == sdp('A'));
    for (unsigned attempt = 1; attempt <= 4; ++attempt) {
        if (attempt == 4) {
            updates->wait(updates->replacements, 1);
            {
                std::lock_guard lock(updates->mutex);
                *request.mutable_display_request() = updates->reselect;
            }
            settings.mutable_stream_settings()->set_audio_enabled(true);
            socket.control(settings);
            auto reply = socket.resume_display();
            const auto &track = reply.at(0).display_status().displays(0);
            require(track.codec() == pb::CODEC_AV1 && !track.mid().empty() && track.mid() != initial.mid());
            unsigned sounds = 0;
            auto pump = [&] {
                require(socket.input(arc::Input{arc::Input::PointerMove, 0, 0, 0, 400, 600}.encode()));
                socket.media([&](pipe::Frame frame) {
                    require(frame.kind != pipe::Kind::Video);
                    sounds += frame.kind == pipe::Kind::Audio;
                }, {}, true);
            };
            require(socket.input(arc::Input{arc::Input::PointerMove, 0, 0, 0, 100, 200}.encode()));
            require(socket.offer_pending() && socket.negotiate(sdp('B'), pump) == sdp('A'));
            require(socket.input(arc::Input{arc::Input::KeyUp, 0, 4}.encode()));
            require(sounds == 4);
        } else if (attempt > 1) {
            updates->wait(updates->layouts, attempt - 1);
        }
        unsigned pending;
        {
            std::lock_guard lock(updates->mutex);
            pending = updates->media + 1;
        }
        auto check = [&](pipe::Frame frame) {
            require(frame.keyframe && frame.data == (attempt == 4 ? av1 : picture) && frame.capture_us == attempt);
        };
        if (!socket.media(check)) {
            updates->wait(updates->media, pending);
            require(socket.media(check));
        }
        require(!socket.offer_pending());
        if (attempt == 1) {
            require(socket.video_feedback(0, false, 3200, false, 12ms, 0, 0));
            require(socket.input(arc::Input{arc::Input::KeyDown, 0, 4}.encode()));
        }
        socket.send("picture");
        updates->wait(updates->notices, attempt);
        require(!socket.offer_pending());
        socket.send("offline");
    }
    require(socket.receive() == "done");
}

void exercise(DirectService &service, const PublicKey &host, Sessions &sessions) {
    boost::asio::io_context io;
    Tcp::socket tcp(io);
    tcp.connect(service.endpoint());
    auto link = Socket::connect(std::move(tcp), "localhost", host.fingerprint(), {});
    auto device = Device::generate();
    auto peer = Peer::host(host);
    link.send(hello(device, "client"));
    link.send(sign(device, Role::Client, Kind::Offer, sdp('A')));
    require(peer.verify(Kind::Answer, link.receive()) == sdp('B'));
    require(link.receive() == "waiting");
    for (unsigned attempt = 1; attempt <= 4; ++attempt) {
        pipe::AgentListener listener;
        agent_test::Child agent(listener.names(), std::to_wstring(attempt));
        auto agent_link = std::move(listener).accept(agent.process.hProcess, deadline());
        pb::AgentReady ready;
        ready.set_session_id(attempt == 3 ? 2 : 1);
        auto monitor = ready.add_monitors();
        monitor->set_primary(true);
        monitor->set_width_px(32);
        monitor->set_height_px(32);
        if (attempt > 1)
            *ready.add_encoders() = codec(pb::CODEC_AV1);
        if (attempt != 4)
            *ready.add_encoders() = codec(pb::CODEC_H264);
        auto commands = std::make_shared<AgentCommandQueue>();
        {
            auto console = service.attach_console(commands, attempt == 1 ? pb::AgentReady{} : ready);
            if (attempt == 1) {
                pb::AgentEvent arrived;
                *arrived.mutable_ready() = ready;
                service.stream_event(commands, std::move(arrived));
            }
            std::jthread writer([&](std::stop_token stop) {
                std::stop_callback close(stop, [&] { commands->close(); });
                commands->forward(agent_link, 3s);
            });
            std::jthread media([&](std::stop_token stop) {
                agent_link.forward_media(agent.process.hProcess, stop, sessions.media);
            });
            if (attempt == 1 || attempt == 4) {
                require(peer.verify(Kind::Offer, link.receive()) == sdp('B'));
                if (attempt == 4)
                    std::this_thread::sleep_for(300ms);
                link.send(sign(device, Role::Client, Kind::Answer, sdp('A')));
            }
            if (attempt == 4) {
                auto timing = arc::unframe<ipc::Controls>(agent_link.receive(deadline()));
                std::cout << "delayed_answer_ms=300 " << timing.messages(0) << std::endl;
            }
            require(link.receive() == "picture");
            pb::AgentCommand shutdown;
            shutdown.set_shutdown(true);
            require(commands->enqueue(std::move(shutdown)));
            agent.join();
        }
        require(link.receive() == "offline");
    }
    link.send("done");
}

void run(char *exe) {
    auto host = platform_device(std::make_shared<arc::test::TestKey>());
    Access store([](auto name, auto password) -> Account {
        require(name == "owner" && password == "fixture");
        return {"owner", pb::ROLE_OWNER};
    });
    pb::Hello policy;
    policy.add_sign_in_methods(pb::SIGN_IN_METHOD_HOST_ACCOUNT);
    Sessions events;
    WorkerBridge bridge(host, store, events);
    DirectService service(bridge, host, "localhost", {boost::asio::ip::address_v4::loopback(), 0}, policy,
                          [] { return Context{Clock::now(), 100}; }, {});
    Child peer(exe, "recovery", "", "");
    auto loop = std::async(std::launch::async, [&] { service.run(std::move(peer.service)); });
    try {
        exercise(service, host.public_key(), events);
    } catch (...) {
        service.stop();
        loop.get();
        throw;
    }
    service.stop();
    loop.get();
}
} // namespace

int main(int argc, char **argv) try {
    if (argc == 1) {
        if (!is_service())
            return 77;
        run(argv[0]);
    } else if (argc == 4 && is_service()) {
        producer(argv[1], std::stoul(argv[2]), std::stoul(argv[3]));
    } else {
        auto inherited = arc::ipc::inherited_worker_channel(argc, argv);
        auto setup = arc::unframe<ipc::Controls>(inherited->receive(deadline()));
        require(setup.messages(0) == "recovery");
        try {
            Transport::run(*inherited, client, [](std::exception_ptr failure) {
                try {
                    std::rethrow_exception(failure);
                } catch (const std::exception &error) {
                    std::cerr << error.what() << std::endl;
                }
            });
        } catch (const std::system_error &error) {
            if (error.code().value() != disconnected)
                throw;
        }
    }
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
