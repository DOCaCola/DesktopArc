// SPDX-License-Identifier: MPL-2.0
#include "direct_service.hpp"
#include "direct_transport.hpp"
#include "session_wake.hpp"
#include "socket.hpp"
#include "worker_fixture.hpp"
#include <boost/asio/io_context.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <future>
#include <thread>

namespace {
using namespace worker_test;
using namespace arc::direct;
using arc::Clock;
using arc::ipc::Frame;
using Json = nlohmann::json;

uint64_t micros(Time at) {
    return std::chrono::duration_cast<std::chrono::microseconds>(at.time_since_epoch()).count();
}

// One common 300 Hz timebase keeps simultaneous 60 Hz video and 100 Hz
// audio in the same order on the producer and every independent reader.
struct Unit {
    unsigned tick;
    unsigned track;
    bool audio() const { return track == 3; }
    Frame frame(uint64_t due) const {
        using arc::ipc::Kind;
        bool key = !audio() && tick % 300 == 0;
        constexpr size_t large[]{150000, 90000, 70000}, small[]{16000, 12000, 8000};
        size_t bytes = audio() ? 160 : key ? large[track] : small[track];
        Frame f{audio() ? Kind::Audio : Kind::Video, uint8_t(audio() ? 0 : track), key,
                uint8_t(audio() ? 0 : track + 1), due, due, due, {}};
        f.data.resize(bytes);
        for (size_t i = 0; i < bytes; ++i)
            f.data[i] = uint8_t(tick * 13 + track * 37 + i * 19);
        return f;
    }
};
std::vector<Unit> schedule(unsigned seconds) {
    std::vector<Unit> units;
    for (unsigned tick = 0; tick < 300 * seconds; ++tick) {
        if (!(tick % 5))
            for (unsigned track = 0; track < 3; ++track)
                units.push_back({tick, track});
        if (!(tick % 3))
            units.push_back({tick, 3});
    }
    return units;
}
struct Distribution {
    std::vector<uint64_t> us;
    Json report() {
        std::ranges::sort(us);
        double total = 0;
        for (auto v : us)
            total += double(v);
        return {{"count", us.size()}, {"mean_us", total / us.size()},
                {"p99_us", us[(99 * (us.size() - 1) + 50) / 100]}, {"max_us", us.back()}};
    }
};
void serve(TransportSocket &socket, unsigned seconds) {
    auto wake = std::make_shared<arc::SessionWake>();
    std::stop_callback stopped(socket.closed(), [wake] { wake->notify(); });
    socket.on_session_update([wake](TransportSocket::Update event) {
        if (std::holds_alternative<TransportSocket::MediaReady>(event))
            wake->notify();
    });
    require(socket.offer() == sdp('A'));
    socket.answer(sdp('B'));
    pb::ControlMessage greeting, login, display;
    greeting.mutable_hello()->set_protocol_major(arc::protocol_major);
    require(socket.control(greeting).size() == 2);
    auto account = login.mutable_sign_in()->mutable_host_account();
    account->set_user_name("viewer");
    account->set_password("fixture");
    auto reply = socket.control(login);
    require(reply.size() == 3 && reply.front().sign_in_result().success());
    pb::ControlMessage sound;
    sound.mutable_stream_settings()->set_audio_enabled(true);
    require(socket.control(sound).empty());
    display.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    require(socket.control(display).at(0).has_display_status());
    require(socket.negotiate(sdp('B')) == sdp('A'));
    auto units = schedule(seconds);
    Distribution audio, video, control, scheduled;
    uint64_t bytes = 0, origin = 0, last = 0;
    require(!socket.media([](Frame) { throw std::runtime_error("unexpected initial frame"); }));
    socket.send("ready");
    for (auto unit : units) {
        auto check = [&](Frame frame) {
            last = micros(Clock::now());
            if (!origin)
                origin = frame.capture_us;
            auto due = origin + uint64_t(unit.tick) * 1000000 / 300;
            auto expected = unit.frame(due);
            require(frame.encode_end_us >= due && frame.encode_end_us <= last);
            expected.encode_end_us = frame.encode_end_us;
            require(frame == expected);
            bytes += frame.data.size();
            (unit.audio() ? audio : video).us.push_back(last - frame.encode_end_us);
            scheduled.us.push_back(last - due);
        };
        while (!socket.media(check))
            require(wake->wait(Clock::now() + 5s) && !socket.closed().stop_requested());
        if (unit.audio() && !(unit.tick % 15)) {
            pb::ControlMessage probe;
            auto start = micros(Clock::now());
            probe.mutable_clock_probe()->set_client_send_us(start);
            auto result = socket.control(probe);
            control.us.push_back(micros(Clock::now()) - start);
            require(result.size() == 1 && result.front().clock_reply().client_send_us() == start);
        }
    }
    require(!socket.media([](Frame) { throw std::runtime_error("duplicate frame"); }));
    Json report{{"bytes", bytes}, {"elapsed_us", last - origin}, {"video", video.report()},
                {"audio", audio.report()}, {"control", control.report()}, {"scheduled", scheduled.report()}};
    socket.send(report.dump());
    require(socket.receive() == "done");
}
struct Events : ServiceEvents {
    AgentMedia source;
    std::promise<void> finished;
    unsigned released = 0;
    Events() {
        pb::AudioFormat layout;
        layout.set_channels(2);
        layout.set_streams(1);
        layout.set_coupled_streams(1);
        layout.set_mapping("\0\1", 2);
        auto bytes = layout.SerializeAsString();
        source.publish({arc::ipc::Kind::AudioFormat, 0, false, 0, 0, 0, 0, {bytes.begin(), bytes.end()}});
    }
    ServiceResponse dispatch(ConnectionId, pb::ControlMessage message) override {
        if (message.has_stream_settings())
            return {};
        require(message.has_display_request());
        pb::ControlMessage response;
        response.mutable_display_status()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        return {{std::move(response)}, source.attach(0b111, true)};
    }
    void action(ConnectionId, Action) override {}
    void input(ConnectionId, std::span<const arc::Input>) override { throw std::runtime_error("viewer input"); }
    void release(ConnectionId) noexcept override {
        if (++released == arc::max_participants)
            finished.set_value();
    }
};
void exercise(DirectService::Endpoint endpoint, const PublicKey &host, Events &events, unsigned seconds) {
    boost::asio::io_context io;
    std::vector<Socket> clients;
    for (int i = 0; i < arc::max_participants; ++i) {
        Tcp::socket tcp(io);
        tcp.connect(endpoint);
        auto &link = clients.emplace_back(Socket::connect(std::move(tcp), "localhost", host.fingerprint(), {}));
        auto device = Device::generate();
        auto peer = Peer::host(host);
        link.send(hello(device, "client"));
        link.send(sign(device, Role::Client, Kind::Offer, sdp('A')));
        require(peer.verify(Kind::Answer, link.receive()) == sdp('B'));
        require(peer.verify(Kind::Offer, link.receive()) == sdp('B'));
        link.send(sign(device, Role::Client, Kind::Answer, sdp('A')));
        require(link.receive() == "ready");
    }
    // Exercise record framing and wrap on a local mapping. The copy and
    // service fanout are measured. No platform agent scheduling is simulated.
    struct alignas(arc::ipc::Header) Mapping {
        std::array<uint8_t, 1024 * 1024> data;
    };
    auto mapping = std::make_unique<Mapping>();
    auto producer = arc::ipc::Ring::initialize(mapping->data);
    auto reader = arc::ipc::Ring::attach(mapping->data);
    auto units = schedule(seconds);
    auto start = std::chrono::time_point_cast<std::chrono::microseconds>(Clock::now() + 20ms);
    uint64_t bytes = 0;
    for (auto unit : units) {
        auto due = start + std::chrono::microseconds(uint64_t(unit.tick) * 1000000 / 300);
        auto frame = unit.frame(micros(due));
        bytes += frame.data.size();
        std::this_thread::sleep_until(due);
        frame.encode_end_us = micros(Clock::now());
        require(producer.push(frame) == arc::ipc::WriteResult::Written);
        events.source.publish(reader.pop().value());
    }
    Json results = Json::array();
    for (auto &client : clients) {
        auto report = Json::parse(client.receive());
        require(report.at("bytes") == bytes && report.at("video").at("count") == seconds * 180 &&
                report.at("audio").at("count") == seconds * 100 &&
                report.at("control").at("count") == seconds * 20);
        results.push_back(std::move(report));
    }
    for (auto &client : clients)
        client.send("done");
    // Keep every TLS client alive until the worker has consumed its final
    // message and closed the session through the service. Otherwise shutdown
    // can interrupt a pending worker request after all reports were read.
    require(events.finished.get_future().wait_for(5s) == std::future_status::ready);
    std::cout << results.dump() << '\n';
}
void run(char *exe, bool measure) {
    auto host = platform_device(std::make_shared<arc::test::TestKey>());
    Access store([](auto name, auto password) -> Account {
        require(name == "viewer" && password == "fixture");
        return {std::string(name), pb::ROLE_VIEWER};
    });
    pb::Hello policy;
    policy.add_sign_in_methods(pb::SIGN_IN_METHOD_HOST_ACCOUNT);
    Events events;
    WorkerBridge bridge(host, store, events);
    DirectService service(bridge, host, "localhost", {boost::asio::ip::address_v4::loopback(), 0}, policy,
                          [] { return Context{Clock::now(), 100}; }, {});
    auto endpoint = service.endpoint();
    Child peer(exe, measure ? "long" : "short", "", "");
#ifndef _WIN32
    peer.service->write_limit = SIZE_MAX;
#endif
    auto loop = std::async(std::launch::async, [&] { service.run(std::move(peer.service)); });
    try {
        exercise(endpoint, host.public_key(), events, measure ? 12 : 1);
    } catch (...) {
        service.stop();
        loop.get();
        throw;
    }
    service.stop();
    loop.get();
#ifndef _WIN32
    peer.join();
#endif
}
} // namespace
int main(int argc, char **argv) try {
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    if (argc == 1 || (argc == 2 && std::string_view(argv[1]) == "--measure")) {
#ifdef _WIN32
        if (!is_service())
            return 77;
#endif
        run(argv[0], argc == 2);
        return 0;
    }
#ifdef _WIN32
    auto inherited = arc::ipc::inherited_worker_channel(argc, argv);
    auto &link = *inherited;
    auto setup = arc::unframe<ipc::Controls>(link.receive(deadline()));
    auto mode = setup.messages(0);
#else
    Stream link(WorkerChannel::Side::Transport, STDIN_FILENO, STDIN_FILENO);
    link.write_limit = SIZE_MAX;
    std::string_view mode = argv[1];
#endif
    require(mode == "long" || mode == "short");
    std::atomic_uint completed = 0;
    try {
        Transport::run(link, [mode, &completed](TransportSocket &socket) {
                           serve(socket, mode == "long" ? 12 : 1);
                           ++completed;
                       },
                       [](std::exception_ptr error) {
                           try {
                               std::rethrow_exception(error);
                           } catch (const std::exception &e) {
                               std::cerr << "Media session failed: " << e.what() << '\n';
                           }
                       });
    } catch (const std::system_error &error) {
        if (error.code().value() != disconnected)
            throw;
    }
    require(completed == arc::max_participants);
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
