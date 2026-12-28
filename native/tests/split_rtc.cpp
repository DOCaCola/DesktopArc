// SPDX-License-Identifier: MPL-2.0
#include "direct_service.hpp"
#include "direct_transport.hpp"
#include "host_channels.hpp"
#include "direct_input.hpp"
#include "stream_session.hpp"
#include "session_end.hpp"
#include "worker_fixture.hpp"
#include "channels.hpp"
#include "ice.hpp"
#include "session_wake.hpp"
#include "media.hpp"
#include "console_audio.hpp"
#include "preferences.hpp"
#include "video_source.hpp"
#include "temp.hpp"
#include <future>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace {
using namespace worker_test;

void peer_session(arc::direct::TransportSocket &stream) {
    auto wake = std::make_shared<arc::SessionWake>();
    auto notify = [wake] { wake->notify(); };
    auto control = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    auto pads = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    auto presence = std::make_shared<std::shared_ptr<rtc::DataChannel>>();
    arc::direct::HostChannels channels(stream, wake);
    arc::ice::Options settings{arc::ice::Policy::DirectOnly, arc::ice::host_ports, "127.0.0.1", {}};
    auto rtc_config = settings.configuration();
    rtc_config.pacedWritable = [wake] { wake->signal_writable(); };
    rtc::PeerConnection connection(rtc_config);
    connection.onDataChannel([control, pads, presence, notify](auto channel) {
        auto label = channel->label();
        if (label == "control" || label == "gamepad" || label == "presence") {
            channel->onAvailable(notify);
            channel->onClosed(notify);
            channel->onOpen(notify);
            channel->onBufferedAmountLow(notify);
            std::atomic_store(label == "control"    ? control.get()
                              : label == "presence" ? presence.get()
                                                    : pads.get(),
                              channel);
            notify();
        }
    });
    connection.onGatheringStateChange([notify](auto) { notify(); });
    connection.setRemoteDescription(
        rtc::Description(std::string(stream.offer()), rtc::Description::Type::Offer));
    connection.setLocalDescription(rtc::Description::Type::Answer);
    auto until = arc::Clock::now() + 10s;
    while (connection.gatheringState() != rtc::PeerConnection::GatheringState::Complete)
        require(wake->wait(until));
    stream.answer(std::string(connection.localDescription().value()));
    std::shared_ptr<rtc::DataChannel> channel;
    while (!(channel = std::atomic_load(control.get())))
        require(wake->wait(until));
    std::shared_ptr<rtc::Track> sound;
    auto send_sound = [&](const arc::ipc::Frame &frame) {
        channels.send_audio(frame);
        if (frame.kind == arc::ipc::Kind::AudioFormat)
            while (channels.flush(*channel, std::atomic_load(presence.get()).get())) {
            }
    };
    auto transfer = [&]() -> std::optional<pb::ControlMessage> {
        if (wake->take_writable())
            channels.resume_audio();
        auto pointer = std::atomic_load(presence.get());
        while (channels.flush(*channel, pointer.get())) {
        }
        if (channels.closed())
            return {};
        if (channels.take_media_ready()) {
            while (stream.media(send_sound)) {
            }
            return {};
        }
        if (auto packet = channel->receive()) {
            auto &bytes = std::get<rtc::binary>(*packet);
            pb::ControlMessage command;
            require(command.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())));
            if (command.has_remove_access()) {
                // Force SCTP closure to overtake the final signaling message.
                channel->close();
                std::this_thread::sleep_for(40ms);
            }
            channels.forward(command);
            while (channels.flush(*channel, pointer.get())) {
            }
            return command;
        }
        if (sound && channels.receive_microphone(*sound))
            return {};
        if (pointer && channels.receive_presence(*pointer))
            return {};
        if (!channel->isClosed() && !channels.closed())
            require(wake->wait(until));
        return {};
    };
    auto process = [&] {
        for (;;) {
            require(!channel->isClosed() && !channels.closed());
            if (auto message = transfer(); message && !message->has_clock_probe())
                return *message;
        }
    };
    auto hello = process();
    require(hello.has_hello());
    require(process().sign_in().has_paired_device());
    std::shared_ptr<rtc::Track> track;
    if (hello.hello().codecs_size()) {
        require(process().has_stream_settings());
        require(process().has_display_request() && stream.offer_pending());
        auto layout = channels.take_layout();
        require(layout && layout->displays_size() == 1 && layout->displays(0).mid() == "screen");
        require(!channels.take_layout());
        rtc::Description::Video desc("screen", rtc::Description::Direction::SendOnly);
        desc.addH264Codec(96);
        desc.addSSRC(100, "screen", "screen", "screen");
        desc.addRtxCodec(120, 96, 90000);
        desc.addRtxSSRC(100, 300, "screen");
        desc.addExtMap({3, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"});
        desc.rtpMap(96)->addFeedback("transport-cc");
        track = connection.addTrack(desc);
        track->onOpen(notify);
        if (hello.hello().device_name().starts_with("Shared fixture")) {
            rtc::Description::Audio audio("sound", rtc::Description::Direction::SendRecv);
            audio.addOpusCodec(111);
            audio.addSSRC(200, "sound", "sound", "sound");
            sound = connection.addTrack(audio);
            sound->onAvailable(notify);
        }
        connection.setLocalDescription(rtc::Description::Type::Offer);
        auto answer = stream.negotiate(std::string(connection.localDescription().value()));
        rtc::Description remote(answer, rtc::Description::Type::Answer);
        connection.setRemoteDescription(remote);
        if (sound)
            channels.negotiate_audio(sound, remote);
        while (!track->isOpen())
            require(wake->wait(until));
        arc::rtp::Pacer pacer;
        arc::rtp::VideoSource source(pacer, {100, 96, arc::rtp::VideoRoute::Repair{300, 120}},
                                     arc::rtp::VideoCodec::H264, "screen");
        require(stream.media([&](arc::ipc::Frame frame) {
            require(frame.kind == arc::ipc::Kind::Video && frame.display == 0 && frame.keyframe &&
                    frame.codec == 1 && frame.capture_us == 100000);
            auto bytes = std::as_bytes(std::span(frame.data));
            source.enqueue(rtc::binary(bytes.begin(), bytes.end()), uint32_t(frame.capture_us * 9 / 100),
                           frame.keyframe);
        }));
        while (stream.media(send_sound)) {
        }
        while (!pacer.empty()) {
            std::this_thread::sleep_until(pacer.due());
            track->send(pacer.take(arc::Clock::now()).value().second);
        }
        if (hello.hello().device_name().starts_with("Shared fixture")) {
            while (!channel->isClosed() && !channels.closed()) {
                if (auto message = transfer())
                    require(message->has_clock_probe() || message->has_input_ownership() ||
                            message->has_log_request() || message->has_remove_access() ||
                            message->has_microphone() || message->has_stream_settings());
            }
            return;
        }
        if (hello.hello().device_name() == "Controller fixture") {
            auto motor = std::make_shared<std::promise<std::string>>();
            auto feedback = motor->get_future();
            stream.on_gamepad_feedback([motor, sent = std::make_shared<std::once_flag>()](std::string bytes) {
                std::call_once(*sent, [&] { motor->set_value(std::move(bytes)); });
            });
            require(process().has_gamepad_arrived());
            std::shared_ptr<rtc::DataChannel> pad;
            while (!(pad = std::atomic_load(pads.get())))
                require(wake->wait(until));
            std::optional<rtc::message_variant> packet;
            while (!(packet = pad->receive()))
                require(!pad->isClosed() && wake->wait(until));
            auto &state = std::get<rtc::binary>(*packet);
            require(!stream.gamepad({reinterpret_cast<const char *>(state.data()), state.size()}));
            require(feedback.wait_until(until) == std::future_status::ready);
            pad->sendBuffer(feedback.get());
            stream.on_gamepad_feedback({});
        }
    }
    // The probe closes signaling after sign-in or the first complete frame.
    stream.receive();
    throw std::runtime_error("unexpected probe signal");
}
struct Controller : VirtualGamepad {
    Motors notify;
    explicit Controller(Motors motors) : notify(std::move(motors)) {}
    void submit(const XboxReport &report) override {
        if (report != XboxReport{}) {
            require(report.buttons == 0x1000 && report.right_x == -1200);
            notify(50, 200);
        }
    }
};
struct ControllerEvents : arc::client::SessionEvents {
    std::stop_source stop;
    bool attached = false, running = false, stopped_on_exit = false;
    void finish() {
        if (attached && running)
            stop.request_stop();
    }
    void gamepad_status(const pb::GamepadStatus &s) override {
        require(s.index() == 1 && s.attached());
        attached = true;
        finish();
    }
    void gamepad_feedback(const pb::GamepadFeedback &f) override {
        require(f.index() == 1);
        if (!f.low_frequency() && !f.high_frequency()) {
            stopped_on_exit = true;
            return;
        }
        require(f.low_frequency() == 50 * 257 && f.high_frequency() == 200 * 257);
        running = true;
        finish();
    }
    void display_offer(const arc::client::SessionAccess &, const pb::Hello &host,
                       const pb::DisplayOffer &, bool renewed) override {
        require(!renewed && host.gamepad_input());
    }
    void streaming(const pb::DisplayStatus &) override {}
    void audio_endpoints(const pb::AudioEndpoints &) override {}
    void host_update(const arc::client::HostUpdate &event) override {
        const auto &list = std::get<pb::Participants>(event);
        require(list.participants_size() == 1 && list.participants(0).id() == list.your_id() &&
                list.participants(0).owns_input());
    }
    void input_ownership(bool granted) override { require(granted); }
    void lock_keys(const pb::LockKeys &) override {}
    void capture_hint(const pb::CaptureHint &) override {}
    void microphone_sending(bool) override {}
    void microphone_unavailable(const std::string &) override { require(false); }
    void reconnecting(uint32_t, const std::string &reason) override {
        throw std::runtime_error("unexpected session reconnect: " + reason);
    }
};
struct TestCable {
    alignas(arc::ipc::Header) std::array<uint8_t, 32768> mapping{};
    arc::ipc::Ring writer = arc::ipc::Ring::initialize(mapping), reader = arc::ipc::Ring::attach(mapping);
    std::atomic_uint opens{}, closes{}, muted{};
    std::atomic_uint started = 0, stopped = 0, received = 0;
    std::atomic_uint decoded = 0, closed = 0;
    struct Output final : arc::console::Cable {
        TestCable &owner;
        explicit Output(TestCable &owner) : owner(owner) {}
        ~Output() override { ++owner.closed; }
        size_t capacity() const override { return 4800; }
        size_t queued() const override { return 0; }
        void write(std::span<const float> frame) override {
            require(frame.size() == arc::audio::frame_samples);
            ++owner.decoded;
        }
        void start() override { require(false); }
    };
    arc::console::ConsoleAudio audio;
    TestCable(AgentMedia &agent, arc::console::AudioDevices &devices, ConsoleEvents &update)
        : audio({}, [&devices] { return devices; },
          [this](const std::string &id) {
              require(id == "console-cable" && closed == stopped);
              return std::make_unique<Output>(*this);
          },
          [this](std::stop_token stop, const pb::StartAudio &start, arc::console::SoundOutput output) {
              require(start.endpoint_id() == "speakers" && opens == closes);
              ++opens;
              arc::console::SoundEncoder encoder(0x63f, start, output);
              std::vector<float> silence(encoder.capture_layout().channels * arc::audio::frame_samples);
              while (!stop.stop_requested()) {
                  require(encoder.submit(silence, output.now_micros()) == 1);
                  std::this_thread::sleep_for(10ms);
              }
              ++closes;
          }, {[this, &agent](const arc::ipc::Frame &frame) {
              auto result = writer.push(frame);
              if (result == arc::ipc::WriteResult::Written)
                  agent.publish(reader.pop().value());
              return result;
          }, [] {
              return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                                 arc::Clock::now().time_since_epoch()).count());
          }}, [&update](pb::AgentEvent event) {
              auto received = arc::unframe<pb::AgentEvent>(arc::frame(event));
              require(update.dispatch(received));
          }, [](std::exception_ptr) { require(false); }) {}
    std::string expected;
    void receive(std::string_view frame) {
        auto command = arc::unframe<pb::AgentCommand>(frame);
        require(audio.dispatch(command));
        if (command.has_stop_audio())
            ++muted;
        if (command.has_start_audio() || command.has_stop_audio())
            return;
        if (command.has_start_microphone()) {
            require(command.start_microphone().endpoint_id() == "console-cable" && started == stopped);
            ++started;
        } else if (command.has_microphone_packet()) {
            require(started == stopped + 1 && command.microphone_packet() == expected);
            ++received;
        } else {
            require(command.stop_microphone() && started == stopped + 1);
            require(closed == started);
            ++stopped;
        }
    }
};
struct Events : ServiceEvents {
    std::atomic_uint successful = 0, released = 0, reads = 0;
    Fingerprint owner_key{};
    AgentMedia source;
    std::set<ConnectionId> offered;
    ServiceResponse dispatch(ConnectionId id, pb::ControlMessage command) override {
        pb::ControlMessage reply;
        if (command.has_stream_settings()) {
            if (!offered.insert(id).second)
                return {};
            auto offer = reply.mutable_display_offer();
            offer->add_modes(pb::DISPLAY_MODE_HOST_DISPLAYS);
            auto monitor = offer->add_monitors();
            monitor->set_primary(true);
            monitor->set_width_px(320);
            monitor->set_height_px(192);
            return {{std::move(reply)}, {}};
        }
        require(command.has_display_request() &&
                command.display_request().mode() == pb::DISPLAY_MODE_HOST_DISPLAYS);
        auto layout = reply.mutable_display_status();
        layout->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        auto display = layout->add_displays();
        display->set_mid("screen");
        display->set_width_px(320);
        display->set_height_px(192);
        display->set_codec(pb::CODEC_H264);
        auto data = arc::test::read("frame.h264");
        auto feed = source.attach(1, true);
        arc::ipc::Frame key{arc::ipc::Kind::Video, 0, true, 1, 100000, 100050, 100800,
                            {data.begin(), data.end()}};
        feed.take = [read = std::move(feed.take), key = std::move(key)](MediaWake wake) mutable -> MediaRead {
            if (!key.data.empty())
                return std::make_shared<const arc::ipc::Frame>(std::exchange(key, {}));
            return read(std::move(wake));
        };
        return {{std::move(reply)}, std::move(feed)};
    }
    void action(ConnectionId, Action action) override {
        if (auto audit = std::get_if<LogsRead>(&action)) {
            require(audit->device == owner_key && audit->account == "Controller");
            ++reads;
        }
        if (std::holds_alternative<SignedIn>(action))
            ++successful;
    }
    void input(ConnectionId, std::span<const arc::Input>) override {
        throw std::runtime_error("unexpected probe input");
    }
    void release(ConnectionId) noexcept override { ++released; }
};
struct Capture {
    std::string expected = arc::test::read("frame.h264");
    std::atomic_uint matches{0};
    static void receive(void *context, uint32_t display, uint32_t codec, bool key, uint64_t time,
                        const uint8_t *bytes, size_t count) {
        auto &capture = *static_cast<Capture *>(context);
        if (!display && codec == 1 && key && time == 100000 &&
            std::string_view(reinterpret_cast<const char *>(bytes), count) == capture.expected)
            ++capture.matches;
    }
};
struct SharedPeer : ControllerEvents {
    arc::client::DirectInput input{arc::keys::Platform::Mac};
    unsigned speakers;
    arc::client::Media media;
    explicit SharedPeer(unsigned speakers = 2) : speakers(speakers), media(speakers) {}
    arc::client::Preferences preferences;
    std::atomic_bool sending = false, cable_present = false;
    std::atomic_uint device_updates = 0, microphone_errors = 0;
    void audio_endpoints(const pb::AudioEndpoints &list) override {
        require(list.endpoints_size() == 1 && list.endpoints(0).id() == "speakers" &&
                list.endpoints(0).is_default());
        if (list.has_microphone_cable())
            require(list.microphone_cable().render_id() == "console-cable" &&
                    list.microphone_cable().capture_name() == "Recording");
        cable_present = list.has_microphone_cable();
        ++device_updates;
    }
    void microphone_unavailable(const std::string &) override { ++microphone_errors; }
    void microphone_sending(bool active) override { sending = active; }
    Capture capture;
    std::atomic_uint participants{0}, mine{0}, owner{0}, pointer{0};
    std::atomic_bool controlling{false};
    std::atomic_uint warnings{0}, logs{0}, errors{0};
    std::future<void> worker;

    void host_update(const arc::client::HostUpdate &event) override {
        if (auto list = std::get_if<pb::Participants>(&event)) {
            mine = list->your_id();
            unsigned active = 0;
            for (auto &entry : list->participants())
                if (entry.owns_input()) {
                    require(active == 0);
                    active = entry.id();
                }
            owner = active;
            participants = unsigned(list->participants_size());
        } else if (auto point = std::get_if<pb::ParticipantPointer>(&event)) {
            require(point->visible() && point->x() == 400 && point->y() == 65535 && !point->display());
            pointer = point->participant();
        } else if (auto tail = std::get_if<pb::HostLogTail>(&event)) {
            if (tail->name() == "arc-host.log.2026-12-01") {
                require(tail->size() == 65543 && tail->text() == "after\n");
            } else {
                require(tail->name() == "arc-agent.log" && tail->size() == 65536 &&
                        tail->text() == std::string(65536, 'a'));
            }
            ++logs;
        } else if (auto error = std::get_if<pb::ErrorReport>(&event)) {
            require(error->message() == "The arc-host.log file could not be read");
            ++errors;
        } else if (auto warning = std::get_if<pb::SessionEndWarning>(&event)) {
            require(warning->reason() == pb::SESSION_END_REASON_TIME_LIMIT && !warning->withdrawn() &&
                    warning->seconds_left() > 0 && warning->seconds_left() <= 2);
            ++warnings;
        } else {
            require(false);
        }
    }
    void input_ownership(bool granted) override { controlling = granted; }
    void start(arc::client::SessionConfig config, const std::string &name) {
        config.events = this;
        config.preferences = &preferences;
        config.device_name = "Shared fixture " + name;
        auto &hello = config.capabilities.emplace();
        hello.add_codecs()->set_codec(pb::CODEC_H264);
        hello.set_audio_channels(speakers);
        arc_client_set_video_sink(media.id(), Capture::receive, &capture);
        worker = std::async(std::launch::async,
                            [this, config] { arc::client::stream(config, media, input, stop.get_token()); });
    }
    void check_active() {
        if (worker.wait_for(0s) == std::future_status::ready) {
            worker.get();
            throw std::runtime_error("shared client ended early");
        }
    }
    void close() {
        stop.request_stop();
        worker.get();
        arc_client_set_video_sink(media.id(), nullptr, nullptr);
    }
    ~SharedPeer() {
        if (worker.valid()) {
            stop.request_stop();
            worker.wait();
            arc_client_set_video_sink(media.id(), nullptr, nullptr);
        }
    }
};
void shared(arc::client::SessionConfig config, const std::filesystem::path &second_key,
            const std::filesystem::path &directory, TestCable &cable,
            arc::console::AudioDevices &devices) {
    SharedPeer first(8), second;
    auto deadline = arc::Clock::now() + 8s;
    auto wait = [&](auto ready) {
        while (!ready()) {
            if (first.worker.valid())
                first.check_active();
            if (second.worker.valid())
                second.check_active();
            require(arc::Clock::now() < deadline);
            std::this_thread::sleep_for(1ms);
        }
    };
    auto playing = [](SharedPeer &peer) {
        std::array<float, 8 * arc::audio::frame_samples> samples;
        return arc_client_read_audio(peer.media.id(), samples.data(), arc::audio::frame_samples, peer.speakers) ==
               arc::audio::frame_samples;
    };
    first.preferences.microphone(true);
    first.start(config, "one");
    wait([&] { return first.capture.matches == 1 && first.controlling && first.participants == 1; });
    wait([&] { return first.sending && cable.started == 1; });
    wait([&] { return playing(first); });
    auto opened = cable.opens.load();
    std::array<float, arc::audio::frame_samples> silence{};
    auto submit = [&](SharedPeer &peer) {
        return arc_client_write_microphone(peer.media.id(), silence.data(), silence.size());
    };
    require(submit(first) == silence.size());
    wait([&] { return cable.received == 1 && cable.decoded == 1; });
    second.preferences.microphone(true);
    config.key = second_key;
    second.start(config, "two");
    wait([&] { return second.capture.matches == 1 && first.participants == 2 && second.participants == 2; });
    wait([&] { return playing(second); });
    require(cable.opens == opened + 1);
    auto muted = cable.muted.load();
    first.preferences.sound(false, false, {}, 0, false);
    second.preferences.sound(false, false, {}, 0, false);
    wait([&] { return cable.muted == muted + 1; });
    require(cable.closes == cable.opens);
    opened = cable.opens;
    while (playing(second)) {
    }
    second.preferences.sound(true, true, "speakers", 0, false);
    wait([&] { return cable.opens == opened + 1 && playing(second); });
    require(first.mine != second.mine && first.owner == first.mine && second.owner == first.mine);
    require(!second.controlling && !second.input.key(4, true) && !second.sending && !submit(second));
    wait([&] { return second.input.pointer({0, 400, 65535}); });
    wait([&] { return first.pointer == second.mine; });
    second.input.observe(false);
    wait([&] {
        return second.controlling && !first.controlling && first.owner == second.mine &&
               second.owner == second.mine;
    });
    wait([&] { return !first.sending && second.sending && cable.stopped == 1 && cable.started == 2; });
    require(!first.input.key(4, true) && !submit(first) && submit(second) == silence.size());
    wait([&] { return cable.received == 2 && cable.decoded == 2; });
    first.preferences.microphone(false);
    wait([&] { return first.cable_present && second.cable_present; });
    require(first.device_updates == 1 && second.device_updates == 1);
    auto active = devices;
    devices.render.pop_back();
    cable.audio.refresh();
    wait([&] {
        return !first.cable_present && !second.cable_present && !second.sending &&
               second.microphone_errors == 1 && cable.stopped == 2;
    });
    require(!first.microphone_errors && !submit(second) && !second.preferences.microphone());
    devices = active;
    cable.audio.refresh();
    wait([&] { return first.cable_present && second.cable_present; });
    require(!second.sending && !submit(second) && cable.started == 2);
    second.preferences.microphone(true);
    wait([&] { return second.sending && cable.started == 3; });
    // Reading logs is an account permission independent of who holds input.
    require(!second.input.request_logs() && first.input.request_logs());
    wait([&] { return first.logs == 2; });
    std::filesystem::create_symlink(directory / "private", directory / "arc-host.log.2026-12-02");
    require(first.input.request_logs());
    wait([&] { return first.logs == 3 && first.errors == 1; });
    wait([&] { return first.input.pointer({0, 400, 65535}); });
    wait([&] { return second.pointer == first.mine; });
    require(second.input.remove_access());
    require(second.worker.wait_for(4s) == std::future_status::ready);
    bool removed = false;
    try {
        second.worker.get();
    } catch (const arc::client::SessionEnded &error) {
        removed = error.reason == ARC_ACCESS_REMOVED;
    }
    arc_client_set_video_sink(second.media.id(), nullptr, nullptr);
    wait([&] { return cable.stopped == 3; });
    require(removed && !second.input.remove_access() && !submit(second));
    wait([&] { return first.participants == 1 && first.owner == 0; });
    require(!first.input.pointer({0, 400, 65535}));
    first.input.observe(false);
    wait([&] { return first.controlling && first.owner == first.mine; });
    first.close();
}
void run(char *exe) {
    // Spawn before the service creates its key, client file or listening socket.
    Child child(exe, "rtc", "", "");
    arc::test::Temp temp;
    arc::client::SessionConfig config;
    config.host = "127.0.0.1";
    config.key = temp.root / "client.key";
    config.paired = true;
    auto signer = std::make_shared<arc::test::TestKey>();
    auto host = platform_device(signer);
    config.pin = host.public_key().fingerprint();
    auto client = Device::load_or_create(config.key);
    Access store([](auto, auto) -> Account { throw std::runtime_error("unexpected sign-in method"); });
    store.pair(client.public_key().fingerprint(), {{"Test", pb::ROLE_VIEWER}, "test", 123});
    auto controller_key = temp.root / "controller.key";
    auto controller = Device::load_or_create(controller_key);
    store.pair(controller.public_key().fingerprint(), {{"Controller", pb::ROLE_OWNER}, "pad", 123});
    auto second_key = temp.root / "second.key";
    auto second = Device::load_or_create(second_key);
    store.pair(second.public_key().fingerprint(), {{"Second", pb::ROLE_CONTROLLER}, "second", 123});
    pb::Hello policy;
    policy.set_gamepad_input(true);
    policy.set_device_name("Split host");
    policy.set_instance_id(123);
    policy.add_sign_in_methods(pb::SIGN_IN_METHOD_PAIRED_DEVICE);
    Events events;
    auto commands = std::make_shared<AgentCommandQueue>();
    std::array<float, arc::audio::frame_samples> silence{};
    auto expected = arc::audio::Encoder(1, 32).push(silence).at(0);
    events.owner_key = controller.public_key().fingerprint();
    events.log_directory = temp.root / "logs";
    std::filesystem::create_directory(events.log_directory);
    auto write_log = [&](const char *name, const std::string &value) {
        std::ofstream out(events.log_directory / name, std::ios::binary);
        out << value;
        out.close();
        require(out.good());
    };
    write_log("private", "excluded");
    write_log("arc-host.log.2026-11-30", "older");
    write_log("arc-host.log.2026-12-01", std::string(65536, 'x') + "\nafter\n");
    write_log("arc-host.log.old", "excluded");
    write_log("arc-agent.log", std::string(65536, 'a'));
    events.gamepad_factory = [](Motors notify) { return std::make_unique<Controller>(std::move(notify)); };
    WorkerBridge bridge(host, store, events);
    std::atomic_uint limit = 0;
    DirectService service(bridge, host, "localhost", {boost::asio::ip::address_v4::loopback(), 0}, policy,
                          [&] {
                              Context context{arc::Clock::now(), 124};
                              context.session_seconds = limit.load();
                              return context;
                          },
                          {});
    config.port = service.endpoint().port();
    auto update = service.attach_console(commands);
    arc::console::AudioDevices devices{{{"speakers", "Speakers", "Hardware"},
                                        {"console-cable", "Playback", "VB-Audio Virtual Cable"}},
                                       {{"capture", "Recording", "VB-Audio Virtual Cable"}}, "speakers"};
    TestCable cable(events.source, devices, update);
    cable.expected.assign(expected.begin(), expected.end());
    cable.audio.refresh();
    std::jthread writer([&](std::stop_token stop) {
        std::stop_callback close(stop, [&] { commands->close(); });
        commands->forward([&](std::string_view frame) { cable.receive(frame); });
    });
    auto loop = std::async(std::launch::async, [&] { service.run(std::move(child.service)); });
    try {
        for (int i = 0; i < 2; ++i) {
            auto result = arc::client::probe(config);
            require(result.signed_in && result.fingerprint == *config.pin &&
                    result.welcome->instance_id() == 123);
        }
        Capture capture;
        arc::client::Media media(2);
        arc_client_set_video_sink(media.id(), Capture::receive, &capture);
        auto result = arc::client::probe(config, &media);
        arc_client_set_video_sink(media.id(), nullptr, nullptr);
        require(result.signed_in && capture.matches == 1);
        auto released = [&](unsigned count) {
            auto until = arc::Clock::now() + 3s;
            while (events.released < count) {
                require(arc::Clock::now() < until);
                std::this_thread::sleep_for(1ms);
            }
        };
        released(3);
        ControllerEvents observer;
        config.events = &observer;
        config.key = controller_key;
        config.device_name = "Controller fixture";
        arc::client::DirectInput input(arc::keys::Platform::Mac);
        pb::GamepadArrived pad;
        pad.set_index(1);
        require(input.connect(pad));
        pb::GamepadState state;
        state.set_index(1);
        state.set_buttons(1);
        state.set_right_x(-1200);
        require(input.update(state));
        arc::client::Media interactive(2);
        arc_client_set_video_sink(interactive.id(), Capture::receive, &capture);
        auto session = std::async(std::launch::async, [&] {
            arc::client::stream(config, interactive, input, observer.stop.get_token());
        });
        if (session.wait_for(12s) != std::future_status::ready)
            observer.stop.request_stop();
        session.get();
        arc_client_set_video_sink(interactive.id(), nullptr, nullptr);
        require(capture.matches == 2 && observer.attached && observer.running && observer.stopped_on_exit);
        released(4);
        shared(config, second_key, events.log_directory, cable, devices);
        require(events.reads == 2);
        released(6);
        limit = 2;
        SharedPeer timed;
        timed.start(config, "timed");
        require(timed.worker.wait_for(6s) == std::future_status::ready);
        bool expired = false;
        try {
            timed.worker.get();
        } catch (const arc::client::SessionEnded &error) {
            expired = error.reason == ARC_SESSION_TIME_LIMIT &&
                      std::string_view(error.what()) == "The session reached the time limit";
        }
        arc_client_set_video_sink(timed.media.id(), nullptr, nullptr);
        require(expired && timed.capture.matches == 1 && timed.warnings == 1);
        released(7);
    } catch (...) {
        service.stop();
        loop.get();
        throw;
    }
    service.stop();
    loop.get();
    child.join();
    require(events.successful == 7 && events.released == 7);
    require(!store.paired(second.public_key().fingerprint()) &&
            store.paired(controller.public_key().fingerprint()));
}
} // namespace
int main(int argc, char **argv) try {
    std::signal(SIGPIPE, SIG_IGN);
    arc::configure_sctp();
    if (argc > 1) {
        Stream link(WorkerChannel::Side::Transport, STDIN_FILENO, STDIN_FILENO);
        try {
            arc::direct::Transport::run(link, peer_session, [](std::exception_ptr error) {
                try {
                    std::rethrow_exception(error);
                } catch (const std::exception &e) {
                    std::cerr << e.what() << '\n';
                }
            });
        } catch (const std::system_error &error) {
            if (error.code().value() != disconnected)
                throw;
        }
    } else {
        run(argv[0]);
        std::cout << "Paired sign-in, media negotiation and H.264 across the split host passed\n";
    }
    rtc::Cleanup().get();
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
