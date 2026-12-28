// SPDX-License-Identifier: MPL-2.0
#include "network_session.hpp"
#include "log.hpp"
#include "rtc_loop.hpp"
#include "rtc_host_fixture.hpp"
#include "channels.hpp"
#include "direct_input.hpp"
#include "direct_service.hpp"
#include "media.hpp"
#include "preferences.hpp"
#include "sharing.hpp"
#include "stream_session.hpp"
#include "user_files.hpp"
#include <system_error>
#include <thread>

namespace {
using namespace worker_test;

struct Controller : VirtualGamepad {
    std::atomic_uint &active;
    Motors notify;
    Controller(std::atomic_uint &count, Motors motors) : active(count), notify(std::move(motors)) { ++active; }
    ~Controller() override { --active; }
    void submit(const XboxReport &report) override {
        if (report.buttons == 0x2000)
            throw std::system_error(std::make_error_code(std::errc::no_such_device));
        if (report.buttons == 0x1000 && report.right_x == -1200)
            notify(50, 200);
    }
};

struct ControllerEvents : arc::client::SessionEvents {
    std::atomic_uint attached = 0, rumbling = 0;
    std::atomic_bool failed = false;
    void gamepad_status(const pb::GamepadStatus &status) override {
        require(status.index() == 1 && status.emulated() == pb::GAMEPAD_KIND_XBOX);
        if (status.attached())
            ++attached;
        else
            failed = !status.message().empty();
    }
    void gamepad_feedback(const pb::GamepadFeedback &feedback) override {
        require(feedback.index() == 1);
        if (feedback.low_frequency() || feedback.high_frequency()) {
            require(feedback.low_frequency() == 50 * 257 && feedback.high_frequency() == 200 * 257);
            ++rumbling;
        }
    }
    void display_offer(const arc::client::SessionAccess &, const pb::Hello &host,
                       const pb::DisplayOffer &, bool) override { require(host.gamepad_input()); }
    void host_update(const arc::client::HostUpdate &) override {}
    void streaming(const pb::DisplayStatus &) override {}
    void audio_endpoints(const pb::AudioEndpoints &) override {}
    void input_ownership(bool) override {}
    void lock_keys(const pb::LockKeys &) override {}
    void capture_hint(const pb::CaptureHint &) override {}
    void microphone_sending(bool) override {}
    void microphone_unavailable(const std::string &) override { require(false); }
    void reconnecting(uint32_t, const std::string &reason) override { throw std::runtime_error(reason); }
};

struct Host : Events {
    std::atomic_uint keys = 0, requests = 0, reports = 0, controllers = 0;
    Host() {
        gamepad_factory = [this](Motors notify) {
            return std::make_unique<Controller>(controllers, std::move(notify));
        };
    }
    // Reports already received when the renewed selection arrived.
    std::atomic_uint retired = 0;
    pb::ControlMessage layout;
    unsigned stream = 0;
    ServiceResponse dispatch(ConnectionId id, pb::ControlMessage command) override {
        if (!command.has_display_request())
            return Events::dispatch(id, std::move(command));
        ServiceResponse response;
        if (!requests) {
            response = Events::dispatch(id, std::move(command));
            response.messages.front().mutable_display_status()->add_monitors()->set_primary(true);
            layout = response.messages.front();
            response.feedback = [this](const ipc::VideoFeedback &) { ++reports; };
        } else if (requests == 1) {
            // The console is still starting. No display is selected.
            retired = reports.load();
        } else {
            response.messages.push_back(layout);
            response.input_displays.set(0);
            response.stream_id = stream = std::max(1u, requests - 1);
        }
        ++requests;
        return response;
    }
    ServiceResponse resume(ConnectionId) override {
        if (stream < 2)
            return {{display_offer()}, {}};
        // The agent starts the same display again.
        ServiceResponse response{{layout}, {}};
        response.input_displays.set(0);
        response.stream_id = ++stream;
        source.publish(first_picture(stream));
        return response;
    }
    void input(ConnectionId, std::span<const arc::Input> batch) override {
        for (auto &item : batch) {
            if (item.code == 4 && (item.kind == arc::Input::KeyDown || item.kind == arc::Input::KeyUp))
                keys |= item.kind == arc::Input::KeyDown ? 1u : 2u;
            std::lock_guard lock(mutex);
            records.push_back(item);
        }
    }
    static arc::ipc::Frame first_picture(uint64_t stream) {
        auto frame = picture(stream * 1000000);
        frame.stream_id = stream;
        return frame;
    }
    std::mutex mutex;
    std::vector<arc::Input> records;
    // The newest record of each kind, and how many arrived
    std::pair<unsigned, arc::Input> last(uint8_t kind) {
        std::lock_guard lock(mutex);
        std::pair<unsigned, arc::Input> result{};
        for (auto &item : records)
            if (item.kind == kind)
                result = {result.first + 1, item};
        return result;
    }
    unsigned positions() {
        using enum arc::Input::Kind;
        return last(PointerMove).first + last(ButtonDown).first + last(PenMove).first + last(Touch).first;
    }
};

// A delayed paste request travels back to the client without opening
// the desktop clipboard or injecting any input on the test machine.
struct Console : AgentCommands, std::enable_shared_from_this<Console> {
    DirectService &service;
    std::atomic_bool pasted = false;
    explicit Console(DirectService &service) : service(service) {}
    bool enqueue(pb::AgentCommand command) noexcept override {
        pb::AgentEvent response;
        if (command.has_clipboard_settings()) {
            response.mutable_clipboard();
        } else if (command.clipboard().has_offer()) {
            auto request = response.mutable_clipboard()->mutable_request();
            request->set_sequence(command.clipboard().offer().sequence());
            request->add_mimes("text/plain");
        } else {
            if (command.clipboard().has_chunk()) {
                auto &chunk = command.clipboard().chunk();
                pasted = chunk.mime() == "text/plain" && chunk.data() == "loopback text";
            }
            return true;
        }
        service.stream_event(shared_from_this(), std::move(response));
        return true;
    }
};
struct Helper : UserCommands, std::enable_shared_from_this<Helper> {
    DirectService &service;
    arc::user::UserFiles files;
    std::atomic_bool received = false;
    Helper(DirectService &service, std::filesystem::path root) : service(service), files(std::move(root)) {}
    std::optional<std::string> unlocked_user() const override { return {}; }
    void post(pb::UserEvent event, uint64_t grant) {
        ipc::UserPacket packet;
        packet.set_event(event.SerializeAsString());
        packet.set_grant(grant);
        service.user_event(shared_from_this(), std::move(packet));
    }
    bool enqueue(ipc::UserPacket packet) override {
        if (packet.has_consumed())
            return true;
        pb::UserCommand command;
        require(command.ParseFromString(packet.command()));
        for (auto &action : files.command(command)) {
            auto &event = std::get<pb::UserEvent>(action);
            if (event.report().stage() == pb::FILE_TRANSFER_STAGE_FINISHED)
                received = true;
            post(std::move(event), packet.grant());
        }
        return true;
    }
};

void exercise(arc::client::SessionConfig config, Host &host, Console &console, Helper &helper,
              const std::filesystem::path &root) {
    using namespace arc::client;
    ControllerEvents motors;
    config.events = &motors;
    DirectInput input{arc::keys::Platform::Mac};
    Media media(2);
    Sharing sharing;
    sharing.configure(arc::clipboard::Settings{true, false});
    sharing.configure(FileOptions{true, false, {}});
    config.sharing = &sharing;
    config.capabilities.emplace().add_codecs()->set_codec(pb::CODEC_H264);
    Preferences preferences;
    config.preferences = &preferences;
    Capture capture;
    arc_client_set_video_sink(media.id(), Capture::receive, &capture);
    std::stop_source stop;
    auto client = std::async(std::launch::async, [&] { stream(config, media, input, stop.get_token()); });
    auto wait = [&](auto done, const char *why) {
        auto until = arc::Clock::now() + 10s;
        while (!done()) {
            if (client.wait_for(2ms) == std::future_status::ready) {
                client.get();
                throw std::runtime_error("native client stopped early");
            }
            if (arc::Clock::now() > until)
                throw std::runtime_error(why);
        }
    };
    try {
        wait([&] { return capture.matches > 0; }, "H.264 picture missing");
        require(input.key(4, true) && input.key(4, false));
        wait([&] { return host.keys == 3; }, "input missing");
        LocalCopy copy{LocalCopy::Kind::Changed, 1};
        copy.content.formats["text/plain"] = "loopback text";
        require(sharing.copy(std::move(copy)));
        wait([&] { return console.pasted.load(); }, "clipboard text missing");
        auto path = root / "example.txt";
        std::ofstream(path, std::ios::binary) << "loopback file";
        require(sharing.send({path}));
        wait([&] { return helper.received.load(); }, "file transfer missing");
        require(arc::test::read(root / "received" / path.filename()) == "loopback file");
        // A renewed offer retires the running display. Its sender stays
        // silent until the same track shows the next selection.
        wait([&] { return host.reports > 0; }, "video feedback missing");
        pb::AgentEvent inventory;
        inventory.mutable_ready();
        console.service.stream_event(console.shared_from_this(), inventory);
        wait([&] { return host.requests == 2; }, "display request after the renewed offer missing");
        auto quiet = arc::Clock::now() + 1200ms;
        wait([&] { return arc::Clock::now() >= quiet; }, "");
        require(host.reports == host.retired);
        capture.captured = 200000;
        console.service.stream_event(console.shared_from_this(), inventory);
        wait([&] { return host.reports > host.retired; }, "renewed display stayed suspended");
        require(host.requests == 3);
        host.source.publish(Events::picture(200000));
        wait([&] { return capture.matches == 2; }, "picture after the renewed offer missing");

        // The next selection uses the same track, so only a picture can show
        // that the client sees the monitor that its positions refer to.
        using enum arc::Input::Kind;
        const Pen pen{{0, 30, 30}, 500, 0, 0, 0, true, false, false};
        const Contact finger{2, {0, 40, 40}}, second{3, {0, 50, 50}};
        wait([&] { return input.pointer({0, 10, 10}); }, "pointer after the picture refused");
        require(input.button({0, 10, 10}, 1, true) && input.pen(pen) && input.touch({&finger, 1}));
        wait([&] { return host.last(Touch).first == 1; }, "touch missing");
        std::array<uint32_t, 1> monitor{0};
        require(preferences.displays(monitor));
        wait([&] { return !input.pointer({0, 11, 11}); }, "pointer accepted without a new picture");
        const auto keys = host.last(KeyDown).first, frames = host.last(TouchFrame).first;
        require(input.key(4, true) && input.key(4, false) && input.move(0, 5, 5) && input.wheel(0, 0, 120));
        require(!input.button({0, 20, 20}, 2, true) && input.button({0, 20, 20}, 1, false));
        require(input.pen(pen) && input.touch({&finger, 1}));
        wait([&] {
            return host.last(TouchFrame).first > frames && host.last(KeyDown).first == keys + 1 &&
                   host.last(RelativeMove).first && host.last(Wheel).first && host.last(ButtonUp).first &&
                   host.last(PenLeave).first;
        }, "input without a position missing");
        // Moves from before the change can still be on their way.
        quiet = arc::Clock::now() + 50ms;
        wait([&] { return arc::Clock::now() >= quiet; }, "");
        const auto positions = host.positions();
        require(host.last(ButtonUp).second.display == arc::max_displays);
        // A picture of the earlier stream that the service reads only now
        host.source.publish(Events::picture(300000));
        quiet = arc::Clock::now() + 200ms;
        wait([&] { return arc::Clock::now() >= quiet; }, "");
        require(!input.pointer({0, 12, 12}) && host.positions() == positions && capture.matches == 2);
        capture.captured = 2000000;
        host.source.publish(Host::first_picture(2));
        wait([&] { return input.pointer({0, 13, 13}); }, "pointer after the new picture refused");
        require(capture.matches == 3);
        // Contacts from before the picture have to leave the glass first.
        const Contact both[]{finger, second};
        require(input.pen(pen) && input.touch(both));
        wait([&] { return host.last(Touch).second.code == 3; }, "new finger missing");
        require(host.last(Touch).first == 2 && host.last(PenMove).first == 1);
        Pen hover = pen;
        hover.touching = false;
        require(input.pen(hover) && input.pen(pen) && input.touch({}) && input.touch({&finger, 1}));
        wait([&] { return host.last(Touch).first == 3 && host.last(PenMove).first == 3; }, "contacts missing");
        // The first keyframe can reach the network session together with the
        // layout. It is sent once and must not be lost.
        for (unsigned stream = 3; stream < 23; ++stream) {
            capture.captured = stream * 1000000;
            console.service.stream_event(console.shared_from_this(), inventory);
            wait([&] { return capture.matches == stream + 1; }, "first picture of the stream lost");
            wait([&] { return input.pointer({0, 14, 14}); }, "pointer after the first picture refused");
        }
        // Use the real unordered channel and control path with an in-memory bus.
        pb::GamepadArrived pad;
        pad.set_index(1);
        require(input.connect(pad));
        wait([&] { return motors.attached == 1; }, "controller arrival missing");
        pb::GamepadState state;
        state.set_index(1);
        state.set_buttons(1);
        state.set_right_x(-1200);
        require(input.update(state));
        wait([&] { return motors.rumbling >= 2; }, "controller rumble or repeat missing");
        require(input.disconnect(1));
        wait([&] { return host.controllers == 0; }, "controller not removed");
        require(input.connect(pad));
        wait([&] { return motors.attached == 2; }, "controller reconnection missing");
        input.observe(true);
        wait([&] { return host.controllers == 0; }, "view-only mode kept the controller");
        input.observe(false);
        // The client suppresses duplicate attachment status after a handoff.
        wait([&] { return host.controllers == 1; }, "ownership did not restore the controller");
        state.set_buttons(2);
        require(input.update(state));
        wait([&] { return motors.failed && host.controllers == 0; }, "controller failure not reported");
        require(input.disconnect(1) && input.connect(pad));
        wait([&] { return motors.attached == 3; }, "controller missing before session teardown");
        stop.request_stop();
        client.get();
    } catch (...) {
        stop.request_stop();
        if (client.valid())
            client.wait();
        throw;
    }
    arc_client_set_video_sink(media.id(), nullptr, nullptr);
}

void run(uint16_t gateway_port, bool test_broker) {
    arc::ice::Options settings{arc::ice::Policy::DirectOnly, arc::ice::ephemeral, "127.0.0.1", {}};
    if (gateway_port) {
        settings.mapping_gateway = [gateway_port] {
            arc::ice::Endpoint router{arc::ice::ip::address_v4::loopback(), gateway_port};
            return arc::ice::Network{router, router};
        };
    }
    auto host = Device::generate();
    std::promise<void> blocked, cancelled;
    std::atomic_bool saw_name{false};
    auto ready_to_stream = blocked.get_future();
    auto stopped = cancelled.get_future();
    auto dial = [&, public_key = host.public_key()](const desktoparc::worker::v1::BrokerOpen &target,
                                                   const arc::direct::Transport::BrokerChannel &link,
                                                   std::stop_token stop) {
        auto address = arc::broker::Address::parse(target.url());
        // A synthetic broker challenge over the real framed worker channel.
        // Stall the broker thread until the service withdraws the connection.
        require(target.proxy_url() == "http://proxy.test:8080");
        require(address.origin == "https://broker.test" && address.pin &&
                address.pin->hex() == std::string(64, 'b'));
        auto nonce = arc::broker::challenge();
        auto response = link.authenticate(address, nonce);
        auto proof = arc::identity::Proof::broker(address.origin, arc::broker::decode_nonce(nonce));
        require(response.at("name") == "Loopback host" &&
                public_key.verify(proof, response.at("signature").get<std::string>()));
        link.subscribe([&](auto presence) {
            if (presence.count() == 1 && presence.users_size() == 1 && presence.users(0) == "Test")
                saw_name = true;
        });
        auto snapshot = link.report(desktoparc::worker::v1::BrokerEvent::WELCOME, "fixture");
        require(snapshot.presence().count() == 0);
        std::mutex mutex;
        std::condition_variable_any wake;
        std::unique_lock lock(mutex);
        blocked.set_value();
        wake.wait(lock, stop, [] { return false; });
        cancelled.set_value();
    };
    arc::test::LoopTransport worker([&](arc::direct::TransportSocket &stream) {
        arc::direct::session(stream, settings);
    }, dial);
    arc::test::Temp temp;
    arc::client::SessionConfig config;
    config.host = "127.0.0.1";
    config.bind = config.host;
    config.key = temp.root / "client.key";
    config.paired = true;
    config.pin = host.public_key().fingerprint();
    auto client = Device::load_or_create(config.key);
    Access store({});
    store.pair(client.public_key().fingerprint(), {{"Test", pb::ROLE_OWNER}, "test", 123});
    pb::Hello policy;
    policy.set_device_name("Loopback host");
    policy.set_instance_id(123);
    policy.set_pen_input(true);
    policy.set_touch_input(true);
    policy.set_gamepad_input(true);
    policy.add_sign_in_methods(pb::SIGN_IN_METHOD_PAIRED_DEVICE);
    Host events;
    events.clipboard.set_from_client(true);
    events.files.set_allowed(true);
    WorkerBridge bridge(host, store, events);
    DirectService service(bridge, host, "localhost", {boost::asio::ip::address_v4::loopback(), 0}, policy,
                          [] { return Context{arc::Clock::now(), 124}; }, {});
    config.port = service.endpoint().port();
    auto console = std::make_shared<Console>(service);
    auto attached = service.attach_console(console);
    auto helper = std::make_shared<Helper>(service, temp.root / "received");
    pb::UserEvent ready;
    ready.mutable_ready();
    helper->post(ready, 0);
    auto loop = std::async(std::launch::async, [&] { service.run(worker.service); });
    try {
        if (test_broker) {
            service.set_broker(std::make_shared<arc::host::BrokerState>(
                "https://Broker.test:443/#sha256=" + std::string(64, 'b'), "http://proxy.test:8080"));
            require(ready_to_stream.wait_for(5s) == std::future_status::ready);
        }
        exercise(config, events, *console, *helper, temp.root);
        if (test_broker) {
            require(saw_name && stopped.wait_for(0s) == std::future_status::timeout);
            service.set_broker(std::make_shared<arc::host::BrokerState>(""));
            require(stopped.wait_for(5s) == std::future_status::ready);
        }
    } catch (...) {
        service.stop();
        loop.get();
        throw;
    }
    service.stop();
    loop.get();
    worker.join();
    require(events.successful == 1 && events.released == 1 && events.controllers == 0);
}
} // namespace
int main(int argc, char **argv) try {
    bool test_broker = argc == 2 && std::string_view(argv[1]) == "--broker";
    require(argc == 1 || test_broker || argc == 3);
    std::string_view mode = argc == 3 ? argv[2] : "";
    arc::configure_sctp();
    arc::test::Temp logs;
    {
        arc::log::Writer writer(logs.root, "arc-host.log");
        run(argc == 3 ? uint16_t(std::stoul(argv[1])) : 0, test_broker);
    }
    std::string lines;
    for (const auto &file : std::filesystem::directory_iterator(logs.root))
        lines += arc::test::read(file.path());
    require((lines.find("router mapping renewal failed") != std::string::npos) == (mode == "renew-failure"));
    require((lines.find("router mapping endpoint changed") != std::string::npos) == (mode == "remap"));
    rtc::Cleanup().get();
    std::cout << "Native client and network session passed" << std::endl;
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
