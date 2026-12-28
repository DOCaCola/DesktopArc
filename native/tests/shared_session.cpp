// SPDX-License-Identifier: MPL-2.0
#include "network_session.hpp"
#include "rtc_loop.hpp"
#include "rtc_host_fixture.hpp"
#include "channels.hpp"
#include "direct_input.hpp"
#include "direct_service.hpp"
#include "media.hpp"
#include "preferences.hpp"
#include "sessions.hpp"
#include "stream_session.hpp"

namespace {
using namespace worker_test;

struct Console : AgentCommands {
    std::atomic_uint starts = 0, stops = 0, refresh = 0, releases = 0;
    std::atomic_uint64_t stream = 0;
    bool enqueue(pb::AgentCommand command) noexcept override {
        if (command.has_start_stream()) {
            stream = command.start_stream().stream_id();
            ++starts;
        }
        if (command.has_stop_stream())
            ++stops;
        if (command.has_request_keyframe())
            ++refresh;
        if (command.has_release_all_input())
            ++releases;
        return true;
    }
};
struct Viewer {
    arc::client::Preferences preferences;
    arc::client::DirectInput input{arc::keys::Platform::Mac};
    arc::client::Media media{2};
    Capture capture;
    std::stop_source stop;
    std::future<void> task;
    Viewer(arc::client::SessionConfig config, const std::filesystem::path &key) {
        config.key = key;
        config.preferences = &preferences;
        arc_client_set_video_sink(media.id(), Capture::receive, &capture);
        task = std::async(std::launch::async, [this, config] {
            arc::client::stream(config, media, input, stop.get_token());
        });
    }
    void close() {
        stop.request_stop();
        task.get();
    }
    ~Viewer() {
        stop.request_stop();
        if (task.valid())
            task.wait();
        arc_client_set_video_sink(media.id(), nullptr, nullptr);
    }
    void wait(auto done, const char *why) {
        auto until = arc::Clock::now() + 8s;
        while (!done()) {
            if (task.wait_for(2ms) == std::future_status::ready) {
                task.get();
                throw std::runtime_error("viewer ended early");
            }
            if (arc::Clock::now() >= until)
                throw std::runtime_error(why);
        }
    }
};

void run() {
    arc::test::LoopTransport worker([](arc::direct::TransportSocket &stream) {
        arc::direct::session(stream, {arc::ice::Policy::DirectOnly, arc::ice::ephemeral, "127.0.0.1", {}});
    });
    arc::test::Temp temp;
    arc::client::SessionConfig config;
    config.host = "127.0.0.1";
    config.bind = config.host;
    config.paired = true;
    auto host = Device::generate();
    config.pin = host.public_key().fingerprint();
    auto first = temp.root / "first", second = temp.root / "second";
    Access store({});
    for (auto &path : {first, second})
        store.pair(Device::load_or_create(path).public_key().fingerprint(), {{"Test", pb::ROLE_OWNER}, "test", 123});
    pb::Hello policy;
    policy.set_device_name("Loopback host");
    policy.set_instance_id(123);
    policy.add_sign_in_methods(pb::SIGN_IN_METHOD_PAIRED_DEVICE);
    Sessions events;
    Audit audit(temp.root);
    events.audit = &audit;
    WorkerBridge bridge(host, store, events);
    DirectService service(bridge, host, "localhost", {boost::asio::ip::address_v4::loopback(), 0}, policy,
                          [] { return Context{arc::Clock::now(), 124}; }, {});
    config.port = service.endpoint().port();
    auto console = std::make_shared<Console>();
    pb::AgentReady ready;
    auto display = ready.add_monitors();
    display->set_device_name("Fixture");
    display->set_primary(true);
    display->set_width_px(320);
    display->set_height_px(192);
    auto codec = ready.add_encoders();
    codec->set_codec(pb::CODEC_H264);
    codec->set_chroma(pb::CHROMA_FORMAT_420);
    codec->set_bit_depth(8);
    *config.capabilities.emplace().add_codecs() = *codec;
    auto attached = service.attach_console(console, ready);
    auto loop = std::async(std::launch::async, [&] { service.run(worker.service); });
    try {
        Viewer lead(config, first);
        auto &data = lead.capture.expected;
        auto frame = [&] {
            events.media.publish({arc::ipc::Kind::Video, 0, true, 1, 100000, 100050, 100800,
                                  {data.begin(), data.end()}, console->stream});
        };
        lead.wait([&] { return console->starts > 0; }, "capture never started");
        frame();
        lead.wait([&] { return lead.capture.matches > 0; }, "first viewer received no frame");
        auto refresh = console->refresh.load();
        Viewer guest(config, second);
        guest.wait([&] { return console->refresh > refresh; }, "participant never subscribed");
        frame();
        guest.wait([&] { return guest.capture.matches > 0; }, "second viewer received no frame");
        lead.close();
        guest.wait([&] { return console->releases > 0; }, "controller input was not released");
        require(console->starts == 1 && console->stops == 0);
        guest.close();
    } catch (...) {
        service.stop();
        loop.get();
        throw;
    }
    service.stop();
    loop.get();
    worker.join();
    require(console->starts == 1 && console->stops == 1);
}
} // namespace
int main() try {
    arc::configure_sctp();
    run();
    rtc::Cleanup().get();
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
