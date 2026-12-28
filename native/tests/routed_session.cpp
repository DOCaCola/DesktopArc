// SPDX-License-Identifier: MPL-2.0
#include "agent_fixture.hpp"
#include "broker_fixture.hpp"
#include "broker_session.hpp"
#include "channels.hpp"
#include "direct_input.hpp"
#include "direct_service.hpp"
#include "host_link.hpp"
#include "installation.hpp"
#include "media.hpp"
#include "network_session.hpp"
#include "preferences.hpp"
#include "rtc_loop.hpp"
#include "rtc_host_fixture.hpp"
#include "sound.hpp"
#include <juice/juice.h>

namespace {
using namespace worker_test;
using namespace broker_fixture;
using namespace arc::client;
constexpr char name[] = "media.example.test";

struct Turn {
    juice_server_t *server;
    Turn() {
        juice_server_credentials_t account{"fixture", "temporary", 4};
        juice_server_config_t config{};
        config.credentials = &account;
        config.credentials_count = 1;
        config.bind_address = config.external_address = "127.0.0.1";
        config.realm = "fixture.test";
        server = juice_server_create(&config);
        check(server);
    }
    ~Turn() { juice_server_destroy(server); }
    Json relays() {
        auto url = "turn:127.0.0.1:" + std::to_string(juice_server_get_port(server)) + "?transport=udp";
        return {{"urls", {url}}, {"username", "fixture"}, {"credential", "temporary"}, {"expires", 9999999999ULL}};
    }
};
struct Host : Events {
    std::atomic_uint keys = 0, selections = 0;
    std::atomic_bool lost = false;
    void ending(ConnectionId id, bool disconnected, Time) override {
        lost = disconnected;
        release(id);
    }
    void input(ConnectionId, std::span<const arc::Input> batch) override {
        for (auto &item : batch)
            if (item.kind == arc::Input::KeyDown)
                ++keys;
    }
    ServiceResponse dispatch(ConnectionId id, pb::ControlMessage command) override {
        bool selected = command.has_display_request();
        auto reply = Events::dispatch(id, std::move(command));
        if (selected) {
            auto display = reply.messages.front().mutable_display_status();
            display->add_monitors()->set_primary(true);
            if (++selections > 1)
                display->mutable_displays(0)->set_mid("second");
        }
        return reply;
    }
};
struct Console : AgentCommands {
    AgentMedia &source;
    std::jthread audio;
    explicit Console(AgentMedia &source) : source(source) {}
    bool enqueue(pb::AgentCommand command) noexcept override {
        if (command.has_stop_audio())
            audio = {};
        if (command.has_start_audio())
            audio = std::jthread([this, start = command.start_audio()](std::stop_token stop) {
                auto now = [] { return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                                  Clock::now().time_since_epoch()).count()); };
                arc::console::SoundEncoder encoder(3, start, {[this](const auto &frame) {
                    source.publish(frame);
                    return arc::ipc::WriteResult::Written;
                }, now});
                std::array<float, 2 * arc::audio::frame_samples> samples{};
                while (!stop.stop_requested()) {
                    encoder.submit(samples, now());
                    std::this_thread::sleep_for(10ms);
                }
            });
        return true;
    }
};
struct Peer : SessionEvents {
    DirectInput input{arc::keys::Platform::Mac};
    Media media{2};
    Preferences preferences;
    Capture capture;
    std::stop_source stop;
    std::future<void> task;
    void start(SessionConfig config) {
        config.events = this;
        config.preferences = &preferences;
        config.capabilities.emplace().add_codecs()->set_codec(pb::CODEC_H264);
        config.capabilities->set_audio_channels(2);
        arc_client_set_video_sink(media.id(), Capture::receive, &capture);
        task = std::async(std::launch::async, [this, config] { stream(config, media, input, stop.get_token()); });
    }
    void wait(auto ready, std::source_location at = std::source_location::current()) {
        auto until = Clock::now() + 8s;
        while (!ready()) {
            if (task.wait_for(2ms) == std::future_status::ready) {
                task.get();
                check(false, at);
            }
            check(Clock::now() < until, at);
        }
    }
    void check_media() {
        wait([&] { return capture.matches > 0; });
        std::array<float, 2 * arc::audio::frame_samples> samples;
        wait([&] { return arc_client_read_audio(media.id(), samples.data(), arc::audio::frame_samples, 2) ==
                          arc::audio::frame_samples; });
    }
    ~Peer() {
        stop.request_stop();
        if (task.valid())
            task.wait();
        arc_client_set_video_sink(media.id(), nullptr, nullptr);
    }
    void display_offer(const SessionAccess &, const pb::Hello &, const pb::DisplayOffer &, bool) override {}
    void streaming(const pb::DisplayStatus &) override {}
    void audio_endpoints(const pb::AudioEndpoints &) override {}
    std::atomic_bool answered = false;
    void host_update(const HostUpdate &event) override {
        if (auto result = std::get_if<pb::ConsoleSignInResult>(&event)) {
            check(!result->signed_in() && result->message() == "Fixture response");
            answered = true;
        }
    }
    void gamepad_status(const pb::GamepadStatus &) override {}
    void gamepad_feedback(const pb::GamepadFeedback &) override {}
    void input_ownership(bool) override {}
    void lock_keys(const pb::LockKeys &) override {}
    void capture_hint(const pb::CaptureHint &) override {}
    void microphone_sending(bool) override {}
    void microphone_unavailable(const std::string &) override { check(false); }
    void reconnecting(uint32_t, const std::string &reason) override { throw std::runtime_error(reason); }
};
void put(WebSocket &socket, const Json &packet) {
    socket.write(net::buffer(packet.dump()));
}
Json take(WebSocket &socket, std::string_view type) {
    for (;;) {
        beast::flat_buffer data;
        socket.read(data);
        auto packet = arc::wire::parse(arc::wire::Link::ToBroker, beast::buffers_to_string(data.data()));
        if (packet.at("type") == "presence" && type != "presence")
            continue;
        check(packet.at("type") == type);
        return packet;
    }
}
Json forward(WebSocket &from, WebSocket &to, std::string_view type) {
    auto packet = take(from, "signal");
    check(packet.at("session_id") == "live" && packet.at("signal").at("type") == type);
    put(to, packet);
    return packet.at("signal");
}
enum class Termination { Account, Bye, Lost, Limit };
void run(std::shared_ptr<WorkerChannel> channel, bool relay, Termination end) {
    Listener proxy;
    FixtureServer server;
    Turn turn;
    auto relays = relay ? turn.relays() : relays_for({}, "fixture", 100);
    auto url = "https://" + std::string(name) + "#sha256=" + server.pin();
    auto host = Device::generate();
    arc::test::Temp temp;
    SessionConfig config;
    config.host = "host";
    config.bind = "127.0.0.1";
    config.key = temp.root / "client.key";
    config.paired = true;
    config.pin = host.public_key().fingerprint();
    auto client = Device::load_or_create(config.key);
    Access store({});
    store.pair(client.public_key().fingerprint(), {{"Test", pb::ROLE_OWNER}, "test", 123});
    auto second = temp.root / "second.key";
    store.pair(Device::load_or_create(second).public_key().fingerprint(), {{"Viewer", pb::ROLE_VIEWER}, "test", 123});
    pb::Hello policy;
    policy.set_device_name("Loopback host");
    policy.set_instance_id(123);
    policy.set_console_sign_in(true);
    policy.add_sign_in_methods(pb::SIGN_IN_METHOD_PAIRED_DEVICE);
    Host events;
    WorkerBridge bridge(host, store, events);
    DirectService service(bridge, host, "localhost", {net::ip::address_v4::loopback(), 0}, policy,
                          [end] {
                              Context context{Clock::now(), 124};
                              if (end == Termination::Limit)
                                  context.session_seconds = 2;
                              return context;
                          }, {});
    // Exercise the real control channel through the worker. There is no
    // provider or Windows account operation in this fixture.
    events.console_sign_in = [&](auto id, auto &device, auto &, auto &credentials) {
        check(device == client.public_key().fingerprint() && credentials.user_name() == "fixture" &&
              credentials.password() == "synthetic");
        pb::ConsoleSignInResult result;
        result.set_message("Fixture response");
        service.console_reply(id)(std::move(result));
    };
    auto console = std::make_shared<Console>(events.source);
    auto attached = service.attach_console(console);
    auto state = std::make_shared<BrokerState>(url, proxy.url, "host", true,
                 relay ? ipc::BrokerOpen::RELAY_ONLY : ipc::BrokerOpen::DIRECT_ONLY);
    service.set_broker(state, BrokerStart::Startup);
    auto loop = std::async(std::launch::async, [&] { service.run(channel); });
    try {
        serve(proxy.accept(), server, name, false, true, [&](WebSocket &first, Json welcome) {
            welcome["device_id"] = "host";
            put(first, welcome);
            check(take(first, "resume").at("session_ids").empty());
            take(first, "presence");
            BrokerRoute route{Address::parse(url), relay ? Mode::Relay : Mode::Direct, proxy.url, config.bind};
            BrokerAccount account(client_profile(client, "peer"), route, nullptr);
            serve(proxy.accept(), server, name, false, true, [&](WebSocket &peer, Json registration) {
                put(peer, registration);
                take(peer, "resume");
                Json entry{{"device_id", "host"}, {"name", "Fixture"}, {"platform", "windows"},
                           {"key", host.public_key().encode()}, {"online", true}, {"users", Json::array()},
                           {"user_count", 0}};
                put(peer, {{"type", "hosts"}, {"hosts", {entry}}});
                Peer viewer;
                config.account = &account;
                viewer.start(config);
                auto request = take(peer, "connect");
                Json invitation{{"type", "incoming"}, {"session_id", "live"}, {"mode", request.at("mode")},
                                {"client", {{"key", client.public_key().encode()}, {"device_id", "client"},
                                            {"name", "Test"}, {"account_name", "Account"}}}, {"relays", relays}};
                put(first, invitation);
                put(peer, {{"type", "session"}, {"session_id", "live"}, {"host", "host"},
                           {"request_id", request.at("request_id")}, {"relays", relays}});
                forward(peer, first, "hello");
                forward(peer, first, "offer");
                auto answer = forward(first, peer, "answer");
                check(answer.at("sdp").get<std::string>().find("a=candidate:") == std::string::npos);
                unsigned count = 0;
                for (;;) {
                    auto line = forward(first, peer, "candidate").at("candidate");
                    if (line.is_null())
                        break;
                    check((line.get<std::string>().find(" typ relay") != std::string::npos) == relay);
                    ++count;
                }
                check(count > 0);
                forward(first, peer, "offer");
                forward(peer, first, "answer");
                viewer.check_media();
                check(viewer.input.console_sign_in("fixture", "synthetic"));
                viewer.wait([&] { return viewer.answered.load(); });
                std::cout << "Picture and audio received" << std::endl;
                if (end == Termination::Limit) {
                    auto bye = take(first, "signal");
                    check(bye.at("signal").at("reason") == "time_limit" && events.released == 1);
                    std::cout << "Host time limit delivered" << std::endl;
                    return;
                }
                if (end != Termination::Account) {
                    put(first, {{"type", "session_ended"}, {"session_id", "unknown"}});
                    if (end == Termination::Lost)
                        put(first, {{"type", "session_ended"}, {"session_id", "live"}});
                    else
                        put(first, {{"type", "signal"}, {"session_id", "live"},
                                    {"signal", {{"type", "bye"}, {"reason", "ended"}, {"message", ""}}}});
                    auto until = Clock::now() + 3s;
                    while (!events.released && Clock::now() < until)
                        std::this_thread::sleep_for(2ms);
                    check(events.released == 1 && events.lost == (end == Termination::Lost));
                    std::cout << "Session termination classified correctly" << std::endl;
                    return;
                }
                beast::get_lowest_layer(first).close();
                viewer.wait([&] { return state->status().phase != BrokerStatus::Connected; });
                viewer.capture.captured = 200000;
                events.source.publish(Events::picture(200000));
                check(viewer.input.key(4, true) && viewer.input.key(4, false));
                viewer.wait([&] { return viewer.capture.matches == 2 && events.keys == 1; });
                std::array<uint32_t, 1> monitor{0};
                viewer.capture.captured = 100000;
                check(viewer.preferences.displays(monitor));
                viewer.wait([&] { return events.selections == 2; });
                std::cout << "Picture and input continued during signaling outage" << std::endl;
                serve(proxy.accept(), server, name, false, true, [&](WebSocket &next, const Json &) {
                    put(next, welcome);
                    check(take(next, "resume").at("session_ids") == Json::array({"live"}));
                    take(next, "presence");
                    forward(next, peer, "offer");
                    forward(peer, next, "answer");
                    viewer.wait([&] { return viewer.capture.matches == 3; });
                    std::cout << "Queued display offer delivered on resume" << std::endl;
                    Peer direct;
                    config.account = nullptr;
                    config.host = "127.0.0.1";
                    config.port = service.endpoint().port();
                    config.key = second;
                    direct.start(config);
                    direct.check_media();
                    check(events.successful == 2 && !events.released);
                    invitation["session_id"] = "waiting";
                    put(next, invitation);
                    // An incompatible request behind the waiting session is a
                    // barrier. It must not be blocked by the missing hello.
                    invitation["session_id"] = "excluded";
                    invitation["mode"] = relay ? "direct_only" : "relay_only";
                    put(next, invitation);
                    check(take(next, "signal").at("session_id") == "excluded");
                    service.set_broker(std::make_shared<BrokerState>(""));
                    std::set<std::string> ended;
                    for (int i = 0; i < 2; ++i) {
                        auto bye = take(next, "signal");
                        check(bye.at("signal").at("reason") == "ended");
                        ended.insert(bye.at("session_id"));
                        if (bye.at("session_id") == "live")
                            put(peer, bye);
                    }
                    check(ended == std::set<std::string>{"live", "waiting"});
                    direct.wait([&] { return events.released == 1; });
                    direct.capture.captured = 300000;
                    events.source.publish(Events::picture(300000));
                    direct.wait([&] { return direct.capture.matches == 2; });
                    std::cout << "Account change ended both invitations and preserved the direct session" << std::endl;
                });
            });
        });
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
    bool system = argc == 2 && std::string_view(argv[1]) == "--service";
    if (system && !agent_test::system_user())
        return 77;
    arc::configure_sctp();
    for (auto [relay, end] : {std::pair{false, Termination::Account}, std::pair{true, Termination::Account},
                              std::pair{false, Termination::Lost}, std::pair{false, Termination::Bye},
                              std::pair{false, Termination::Limit}}) {
        std::cout << (relay ? "Relay only" : "Direct only") << std::endl;
        if (system) {
            wchar_t path[32768];
            auto size = GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
            check(size && size < std::size(path));
            auto process = arc::host::network(std::filesystem::path(path).parent_path() / "arc-network.exe");
            process->send(arc::frame(desktoparc::worker::v1::NetworkSettings{}), Clock::now() + 5s);
            run(process, relay, end);
        } else {
            arc::test::LoopTransport worker([](auto &stream) {
                arc::direct::session(stream, {arc::ice::Policy::DirectOnly, arc::ice::ephemeral, "127.0.0.1", {}});
            }, arc::direct::host_link);
            run(worker.service, relay, end);
            worker.join();
        }
    }
    rtc::Cleanup().get();
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
