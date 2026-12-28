// SPDX-License-Identifier: MPL-2.0
// The host's pointer, capture hint and lock keys on the way to real clients.
#include "network_session.hpp"
#include "rtc_loop.hpp"
#include "rtc_host_fixture.hpp"
#include "channels.hpp"
#include "direct_input.hpp"
#include "direct_service.hpp"
#include "media.hpp"
#include "preferences.hpp"
#include "stream_session.hpp"
#include <list>
#ifdef __linux__
#include <cstring>
#include <sys/socket.h>
// DTLS application data of both peers waits here during a stall. ICE and the
// signaling connection go on.
struct Held {
    int fd;
    std::vector<std::byte> data;
    sockaddr_storage address{};
    socklen_t length = 0;
};
static std::mutex held_mutex;
static std::vector<Held> held;
static bool holding = false;
extern "C" ssize_t __real_sendto(int, const void *, size_t, int, const sockaddr *, socklen_t);
extern "C" ssize_t __wrap_sendto(int fd, const void *data, size_t size, int flags, const sockaddr *address,
                                 socklen_t length) {
    if (size >= 13 && static_cast<const uint8_t *>(data)[0] == 23) {
        std::lock_guard guard(held_mutex);
        if (holding) {
            auto first = static_cast<const std::byte *>(data);
            auto &packet = held.emplace_back(Held{fd, {first, first + size}});
            std::memcpy(&packet.address, address, length);
            packet.length = length;
            return ssize_t(size);
        }
    }
    return __real_sendto(fd, data, size, flags, address, length);
}
static void stall() {
    std::lock_guard guard(held_mutex);
    holding = true;
}
static size_t resume() {
    std::lock_guard guard(held_mutex);
    holding = false;
    for (const auto &packet : held)
        __real_sendto(packet.fd, packet.data.data(), packet.data.size(), 0,
                      reinterpret_cast<const sockaddr *>(&packet.address), packet.length);
    return std::exchange(held, {}).size();
}
#endif

namespace {
using namespace worker_test;

struct Console : AgentCommands {
    bool enqueue(pb::AgentCommand) noexcept override { return true; }
};
struct Agent {
    DirectService &service;
    std::shared_ptr<Console> commands = std::make_shared<Console>();
    ConsoleEvents events = service.attach_console(commands);
    explicit Agent(DirectService &service) : service(service) {}
    void send(pb::AgentEvent event) const { service.stream_event(commands, std::move(event)); }
};

// Two displays, because a client shows the pointer on the one named last.
struct Host : Events {
    ServiceResponse dispatch(ConnectionId id, pb::ControlMessage command) override {
        const bool selects = command.has_display_request();
        auto response = Events::dispatch(id, std::move(command));
        if (selects) {
            auto &layout = *response.messages.front().mutable_display_status();
            auto second = layout.add_displays();
            *second = layout.displays(0);
            second->set_display(1);
            second->set_mid("second");
            response.media->video.set(1);
            response.input_displays.set(1);
        }
        return response;
    }
};

// Keeps shapes by the rule of the app. A hash that it does not know is a
// pointer that the user would not see.
struct Pointer : arc::client::SessionEvents {
    std::mutex mutex;
    std::list<uint64_t> kept;
    std::vector<std::pair<uint64_t, bool>> shapes;
    pb::CursorShape latest;
    std::vector<pb::CursorPosition> positions;
    std::vector<pb::CaptureHint> hints;
    std::vector<pb::LockKeys> locks;
    bool unknown = false, layout = false;

    void host_update(const arc::client::HostUpdate &update) override {
        std::lock_guard lock(mutex);
        if (auto position = std::get_if<pb::CursorPosition>(&update)) {
            positions.push_back(*position);
        } else if (auto message = std::get_if<pb::CursorMessage>(&update)) {
            const bool pixels = message->has_shape();
            const auto hash = pixels ? message->shape().hash() : message->shape_hash();
            if (pixels) {
                latest = message->shape();
                kept.remove(hash);
                kept.push_back(hash);
                if (kept.size() > 64)
                    kept.pop_front();
            } else {
                unknown |= std::ranges::find(kept, hash) == kept.end();
            }
            shapes.emplace_back(hash, pixels);
        }
    }
    void capture_hint(const pb::CaptureHint &hint) override {
        std::lock_guard lock(mutex);
        hints.push_back(hint);
    }
    void lock_keys(const pb::LockKeys &keys) override {
        std::lock_guard lock(mutex);
        locks.push_back(keys);
    }
    void streaming(const pb::DisplayStatus &) override {
        std::lock_guard lock(mutex);
        layout = true;
    }
    void display_offer(const arc::client::SessionAccess &, const pb::Hello &, const pb::DisplayOffer &,
                       bool) override {}
    void audio_endpoints(const pb::AudioEndpoints &) override {}
    void gamepad_status(const pb::GamepadStatus &) override {}
    void gamepad_feedback(const pb::GamepadFeedback &) override {}
    void input_ownership(bool) override {}
    void microphone_sending(bool) override {}
    void microphone_unavailable(const std::string &) override {}
    void reconnecting(uint32_t, const std::string &reason) override { throw std::runtime_error(reason); }
};

struct Viewer {
    Pointer pointer;
    arc::client::Preferences preferences;
    arc::client::DirectInput input{arc::keys::Platform::Mac};
    arc::client::Media media{2};
    std::stop_source stop;
    std::future<void> task;
    Viewer(arc::client::SessionConfig config, const std::filesystem::path &key) {
        config.key = key;
        config.events = &pointer;
        config.preferences = &preferences;
        task = std::async(std::launch::async, [this, config] {
            arc::client::stream(config, media, input, stop.get_token());
        });
        wait([](Pointer &p) { return p.layout; }, "layout missing");
    }
    ~Viewer() {
        stop.request_stop();
        if (task.valid())
            task.wait();
    }
    void close() {
        stop.request_stop();
        task.get();
    }
    void wait(auto done, const char *why) {
        const auto until = arc::Clock::now() + 8s;
        while (true) {
            {
                std::lock_guard lock(pointer.mutex);
                require(!pointer.unknown);
                if (done(pointer))
                    return;
            }
            if (task.wait_for(1ms) == std::future_status::ready) {
                task.get();
                throw std::runtime_error("viewer ended early");
            }
            if (arc::Clock::now() >= until)
                throw std::runtime_error(why);
        }
    }
    // The next shape that this viewer gets, and whether its pixels came along.
    std::pair<uint64_t, bool> next(size_t seen) {
        wait([&](Pointer &p) { return p.shapes.size() > seen; }, "pointer shape missing");
        std::lock_guard lock(pointer.mutex);
        require(pointer.shapes.size() == seen + 1);
        return pointer.shapes.back();
    }
    size_t shapes() {
        std::lock_guard lock(pointer.mutex);
        return pointer.shapes.size();
    }
};

pb::AgentEvent shape(uint64_t hash, uint32_t width = 32, uint32_t height = 32) {
    pb::AgentEvent event;
    auto &image = *event.mutable_cursor();
    image.set_hash(hash);
    image.set_width(width);
    image.set_height(height);
    image.set_hotspot_x(-1);
    image.set_hotspot_y(-1);
    image.set_scale_percent(200);
    std::string pixels(size_t(width) * height * 4, '\0');
    for (size_t i = 0; i < pixels.size(); ++i)
        pixels[i] = char(i * 31 + hash);
    image.set_argb(std::move(pixels));
    image.set_inversion_mask(std::string(size_t(width + 7) / 8 * height, '\x55'));
    return event;
}
pb::AgentEvent position(uint32_t display, uint32_t sequence) {
    pb::AgentEvent event;
    auto &point = *event.mutable_cursor_position();
    point.set_display(display);
    point.set_x(sequence);
    point.set_y(60000);
    point.set_visible(true);
    point.set_last_pointer_sequence(sequence);
    return event;
}
pb::AgentEvent hint(bool confined) {
    pb::AgentEvent event;
    event.mutable_capture_hint()->set_cursor_confined(confined);
    return event;
}
pb::AgentEvent locks(bool num) {
    pb::AgentEvent event;
    event.mutable_lock_keys()->set_num_lock(num);
    return event;
}
bool same(const pb::CursorShape &a, const pb::CursorShape &b) {
    return a.SerializeAsString() == b.SerializeAsString();
}

void exercise(DirectService &service, const arc::client::SessionConfig &config, const std::filesystem::path &root) {
    auto agent = std::make_unique<Agent>(service);
    auto send = [&](pb::AgentEvent event) { agent->send(std::move(event)); };

    Viewer lead(config, root / "first");
    send(hint(true));
    send(locks(true));
    lead.wait([](Pointer &p) { return p.hints.size() == 1 && p.locks.size() == 1; }, "hint or lock keys missing");
    require(lead.pointer.hints[0].cursor_confined() && lead.pointer.locks[0].num_lock());

    // The largest pointer, once wide and once with the largest mask.
    for (const auto &event : {shape(1000, 256, 256), shape(1001, 1, 65536)}) {
        const auto seen = lead.shapes();
        send(event);
        require(lead.next(seen) == std::pair(event.cursor().hash(), true));
        require(same(lead.pointer.latest, event.cursor()));
    }
    // Above that the previous pointer stays and the session goes on.
    auto seen = lead.shapes();
    send(shape(1002, 257, 256));
    send(shape(1001, 1, 65536));
    require(lead.next(seen) == std::pair(uint64_t(1001), false));

    // A viewer that joins gets everything but the position at once.
    {
        Viewer guest(config, root / "second");
        guest.wait([](Pointer &p) { return p.shapes.size() == 1 && p.hints.size() == 1 && p.locks.size() == 1; },
                   "current values missing after sign-in");
        require(guest.pointer.shapes[0] == std::pair(uint64_t(1001), true) && guest.pointer.positions.empty());
        require(guest.pointer.hints[0].cursor_confined() && guest.pointer.locks[0].num_lock());
        // The client maps both displays only once it knows the layout.
        for (auto display : {0u, 1u, 0u}) {
            const auto sequence = 1 + uint32_t(guest.pointer.positions.size());
            send(position(display, sequence));
            for (auto viewer : {&lead, &guest}) {
                viewer->wait([&](Pointer &p) { return p.positions.size() == sequence; }, "pointer position missing");
                const auto &last = viewer->pointer.positions.back();
                require(last.display() == display && last.x() == sequence && last.y() == 60000 && last.visible());
            }
        }
        // Pixels that one viewer has are still new to the other.
        seen = lead.shapes();
        send(shape(1000, 256, 256));
        require(lead.next(seen) == std::pair(uint64_t(1000), false));
        require(guest.next(1) == std::pair(uint64_t(1000), true));
        guest.close();
    }

    // A new agent. Only its events count, and the client keeps its shapes.
    const auto previous = agent->commands;
    agent.reset();
    agent = std::make_unique<Agent>(service);
    seen = lead.shapes();
    service.stream_event(previous, shape(1003));
    send(hint(false));
    send(locks(false));
    send(shape(1001, 1, 65536));
    require(lead.next(seen) == std::pair(uint64_t(1001), false));
    lead.wait([](Pointer &p) { return p.hints.size() == 2 && p.locks.size() == 2; }, "new agent's values missing");
    require(!lead.pointer.hints[1].cursor_confined() && !lead.pointer.locks[1].num_lock());

    // Both sides keep the last 64 shapes in the order their pixels arrived.
    auto show = [&](uint64_t hash) {
        const auto count = lead.shapes();
        send(shape(hash));
        const auto [name, pixels] = lead.next(count);
        require(name == hash);
        return pixels;
    };
    for (uint64_t hash = 0; hash < 70; ++hash)
        require(show(hash));
    require(!show(6) && !show(69));
    require(show(5) && show(6));
    // A repeated hash does not keep a shape longer.
    require(!show(8) && show(100) && show(8) && !show(100));
    require(lead.pointer.kept.size() == 64);

#ifdef __linux__
    // A path that stands still must not fill up with old positions.
    size_t positions = lead.pointer.positions.size();
    seen = lead.shapes();
    stall();
    for (uint32_t n = 1; n <= 500; ++n) {
        send(position(n % 2, 1000 + n));
        if (n % 20 == 0)
            send(shape(200 + n / 20));
        std::this_thread::sleep_for(1ms);
    }
    const auto packets = resume();
    lead.wait([&](Pointer &p) {
        return p.positions.size() > positions && p.positions.back().x() == 1500 && p.shapes.back().first == 225;
    }, "latest pointer missing after the stall");
    {
        std::lock_guard lock(lead.pointer.mutex);
        positions = lead.pointer.positions.size() - positions;
        seen = lead.pointer.shapes.size() - seen;
        require(lead.pointer.positions[lead.pointer.positions.size() - 2].x() == 1499);
    }
    std::cout << "Stall held " << packets << " packets, then " << positions << " of 500 positions and " << seen
              << " of 25 shapes arrived" << std::endl;
    require(positions <= 80 && seen <= 3);
#endif
    const auto current = lead.pointer.shapes.back().first;
    lead.close();

    // The same client connects again with an empty cache.
    Viewer again(config, root / "first");
    const auto last = again.next(0);
    require(last.second && last.first == current);
    again.close();
}

void run() {
    arc::test::LoopTransport worker([](arc::direct::TransportSocket &stream) {
        arc::direct::session(stream, {arc::ice::Policy::DirectOnly, arc::ice::ephemeral, "127.0.0.1", {}});
    });
    arc::test::Temp temp;
    arc::client::SessionConfig config;
    config.host = "127.0.0.1";
    config.bind = config.host;
    config.paired = true;
    config.capabilities.emplace().add_codecs()->set_codec(pb::CODEC_H264);
    auto key = Device::generate();
    config.pin = key.public_key().fingerprint();
    Access store({});
    for (auto name : {"first", "second"})
        store.pair(Device::load_or_create(temp.root / name).public_key().fingerprint(),
                   {{"Test", pb::ROLE_OWNER}, "test", 123});
    pb::Hello policy;
    policy.set_device_name("Loopback host");
    policy.set_instance_id(123);
    policy.add_sign_in_methods(pb::SIGN_IN_METHOD_PAIRED_DEVICE);
    Host host;
    WorkerBridge bridge(key, store, host);
    DirectService service(bridge, key, "localhost", {boost::asio::ip::address_v4::loopback(), 0}, policy, [] {
        Context context{arc::Clock::now(), 124};
        context.session_joining = true;
        return context;
    }, {});
    config.port = service.endpoint().port();
    auto loop = std::async(std::launch::async, [&] { service.run(worker.service); });
    try {
        exercise(service, config, temp.root);
    } catch (...) {
        service.stop();
        loop.get();
        throw;
    }
    service.stop();
    loop.get();
    worker.join();
}
} // namespace
int main() try {
    arc::configure_sctp();
    run();
    rtc::Cleanup().get();
    std::cout << "Pointer, capture hint and lock keys passed" << std::endl;
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
