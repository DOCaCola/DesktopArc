// SPDX-License-Identifier: MPL-2.0
#include "direct_service.hpp"
#include "log.hpp"
#include "temp.hpp"
#include "direct_transport.hpp"
#include "socket.hpp"
#include "signals.hpp"
#include "tls_context.hpp"
#include "worker_fixture.hpp"
#include <boost/asio/io_context.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <algorithm>
#include <csignal>
#include <future>
#include <mutex>
#include <thread>
#include <utility>

namespace {
using namespace worker_test;
using namespace arc::direct;
namespace beast = boost::beast;

template <class Op> void invalid(Op operation) {
    try {
        operation();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("invalid worker command accepted");
}
arc::ipc::Frame media_record() {
    arc::ipc::Frame frame{arc::ipc::Kind::Video, 0, true, 1, 100000, 100050, 100800, {}};
    frame.data.resize(arc::ipc::media_chunk_limit * 2 + 23);
    for (size_t i = 0; i < frame.data.size(); ++i)
        frame.data[i] = uint8_t(i * 19);
    return frame;
}
class TestPad final : public VirtualGamepad {
    Motors notify;

  public:
    explicit TestPad(Motors signal) : notify(std::move(signal)) {}
    void submit(const XboxReport &report) override {
        if (report == XboxReport{})
            return;
        require(report == XboxReport{0x1401, 255, 0, -32768, 0, 0, 0});
        notify(255, 17);
    }
};
void check_gamepad(TransportSocket &socket) {
    auto signal = std::make_shared<std::promise<bool>>();
    auto repeated = signal->get_future();
    auto count = std::make_shared<unsigned>(0);
    socket.on_gamepad_feedback([signal, count](std::string bytes) {
        if (*count >= 2)
            return;
        pb::GamepadMessage msg;
        auto sequence = ++*count;
        if (!msg.ParseFromString(bytes) || !msg.has_feedback() || msg.feedback().index() != 2 ||
            msg.feedback().low_frequency() != 65535 || msg.feedback().high_frequency() != 4369 ||
            msg.feedback().sequence() != sequence) {
            *count = 2;
            signal->set_value(false);
        } else if (sequence == 2) {
            signal->set_value(true);
        }
    });
    pb::ControlMessage connect;
    connect.mutable_gamepad_arrived()->set_index(2);
    auto response = socket.control(connect);
    require(response.size() == 1 && response.front().gamepad_status().attached() &&
            response.front().gamepad_status().index() == 2);
    pb::GamepadMessage msg;
    auto state = msg.mutable_state();
    state->set_index(2);
    state->set_buttons(1 | 32 | 2048);
    state->set_sequence(123);
    state->set_left_trigger(65536);
    state->set_left_x(-40000);
    require(!socket.gamepad(msg.SerializeAsString()));
    state->set_sequence(124);
    require(!socket.gamepad(msg.SerializeAsString()));
    state->set_sequence(122);
    state->set_buttons(0);
    require(!socket.gamepad(msg.SerializeAsString()));
    require(repeated.wait_for(2s) == std::future_status::ready && repeated.get());
    connect.mutable_gamepad_removed()->set_index(2);
    require(socket.control(connect).empty());
    socket.on_gamepad_feedback({});
    invalid([&] { socket.gamepad({}); });
}
void serve(TransportSocket &socket) {
    auto member = socket.offer() == sdp('C');
    auto first = socket.offer() == sdp('A');
    auto fragmented = socket.offer() == sdp('D');
    require(first || member || fragmented || socket.offer() == sdp('E'));
    struct Updates {
        std::promise<pb::Participants> approved;
        std::promise<void> media;
        std::atomic_uint shared{0}, released{0}, pointers{0};
        std::atomic_bool valid{true};
        bool authorized = false;
    };
    auto updates = std::make_shared<Updates>();
    auto approved = updates->approved.get_future();
    auto media = updates->media.get_future();
    socket.on_session_update([updates, member](TransportSocket::Update event) {
        if (std::holds_alternative<TransportSocket::MediaReady>(event)) {
            updates->media.set_value();
            return;
        }
        // A retirement between two reads arrives here. The next read reports it too.
        if (std::holds_alternative<TransportSocket::Departure>(event))
            return;
        if (auto pointer = std::get_if<pb::ParticipantPointer>(&event)) {
            if (!pointer->visible() || pointer->x() != 500 || !pointer->participant())
                updates->valid = false;
            ++updates->pointers;
            return;
        }
        auto &message = std::get<pb::ControlMessage>(event);
        if (message.has_sign_in_result())
            updates->authorized =
                message.sign_in_result().success() && message.sign_in_result().role() == pb::ROLE_CONTROLLER;
        if (message.has_input_ownership() && !message.input_ownership().owns_input())
            ++updates->released;
        if (message.has_participants() && message.participants().participants_size() == 2) {
            if (++updates->shared == 1 && member) {
                if (!updates->authorized || updates->released != 1)
                    updates->valid = false;
                updates->approved.set_value(message.participants());
            }
        }
    });
    pb::ControlMessage hello, login;
    hello.mutable_hello()->set_protocol_major(arc::protocol_major);
    invalid([&] { socket.control(hello); });
    invalid([&] { socket.input(arc::Input{4, 1, 1, 1, 20, 30, 1, 0, 42}.encode()); });
    socket.answer(sdp('B'));
    invalid([&] { socket.control({}); });
    invalid([&] { socket.input({}); });
    invalid([&] { socket.input(arc::Input{12, 1, 0, 0, 20, 30, 0, 0, 1}.encode()); });
    invalid([&] { socket.answer(sdp('C')); });
    require(socket.control(hello).size() == 2);
    if (member) {
        auto guest = login.mutable_sign_in()->mutable_attended();
        guest->set_requester_name("Guest");
        guest->set_control(true);
        require(socket.control(login).empty());
        require(approved.wait_for(2s) == std::future_status::ready);
        auto list = approved.get();
        require(updates->valid && list.participants(0).owns_input() && !list.participants(1).owns_input() &&
                list.participants(1).id() == list.your_id());
        pb::PresencePointer point;
        point.set_visible(true);
        point.set_x(500);
        require(socket.presence(point));
        pb::ControlMessage take;
        take.mutable_input_ownership()->set_owns_input(true);
        auto reply = socket.control(take);
        require(reply.size() == 2 && reply[0].input_ownership().owns_input() &&
                reply[1].participants().participants(1).owns_input());
        require(!socket.presence(point));
    } else {
        auto account = login.mutable_sign_in()->mutable_host_account();
        account->set_user_name("test");
        account->set_password("fixture");
        auto reply = socket.control(login);
        require(reply.size() == 3 && reply.front().sign_in_result().success() &&
                reply[1].input_ownership().owns_input() && reply[2].participants().participants_size() == 1);
    }
    check_gamepad(socket);
    // No monitor has been selected for input.
    require(!socket.input(arc::Input{4, 1, 1, 1, 20, 30, 1, 0, 42}.encode()));
    pb::ControlMessage display;
    display.mutable_display_request()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
    require(!socket.offer_pending());
    invalid([&] { socket.negotiate(sdp('B')); });
    // An idle signaling read must also accept the next signed answer.
    socket.check_signaling();
    auto layout = socket.control(display);
    require(layout.size() == 1 && layout.front().has_display_status() && socket.offer_pending());
    invalid([&] { socket.negotiate(sdp('C')); });
    invalid([&] { socket.media([](arc::ipc::Frame) {}); });
    if (fragmented) {
        // The rest of the message arrives only after the client hears from
        // us. Neither a failed pump nor an expired poll may lose its start.
        struct PumpFailure {};
        unsigned turns = 0;
        try {
            socket.negotiate(sdp('B'), [&] {
                if (++turns == 3)
                    throw PumpFailure{};
            });
            throw std::runtime_error("media pump failure ignored");
        } catch (const PumpFailure &) {
        }
        socket.check_signaling(200ms);
        socket.send("idle");
        socket.check_signaling(2s);
        throw std::runtime_error("missing explicit end");
    }
    require(socket.negotiate(sdp('B')) == sdp(member ? 'C' : first ? 'A' : 'E'));
    require(!socket.offer_pending());
    require(!socket.media([](arc::ipc::Frame) { throw std::runtime_error("premature media"); }));
    require(media.wait_for(2s) == std::future_status::ready);
    for (unsigned i = 0; i < 2; ++i) {
        unsigned turns = 0;
        require(socket.media([&](arc::ipc::Frame frame) { require(turns == 2 && frame == media_record()); },
                             [&] {
                                 // This session has no input grant. Its request still
                                 // completes between reads without corrupting the record.
                                 require(!socket.input(arc::Input{4, 1, 1, 1, 20, 30, 1, 0, 42}.encode()));
                                 ++turns;
                             }));
    }
    require(!socket.media([](arc::ipc::Frame) { throw std::runtime_error("duplicate media"); }));
    auto payload = socket.receive();
    if (first) {
        require(updates->valid && updates->shared == 2 && updates->released == 1 && updates->pointers == 1);
        pb::ControlMessage pad;
        pad.mutable_gamepad_arrived()->set_index(2);
        require(socket.control(pad).at(0).error().code() == pb::ERROR_CODE_NOT_PERMITTED);
    }
    socket.send(payload);
    if (first)
        throw std::runtime_error("simulated closing data channel send failure");
    if (member) {
        socket.check_signaling(2s);
        throw std::runtime_error("missing explicit end");
    } else {
        socket.receive();
        throw std::runtime_error("unexpected signal after final exchange");
    }
}
// Keeps why each connection ended, as the audit log of the host gets it.
struct Ends final : SessionAudit {
    std::mutex mutex;
    std::vector<std::string> reasons;
    unsigned count(std::string_view reason) {
        std::lock_guard lock(mutex);
        return unsigned(std::ranges::count(reasons, reason));
    }
    void begin(uint64_t, const Fingerprint &, std::string) override {}
    void connected(uint64_t, const std::string &) override {}
    void end(uint64_t, std::string_view reason) override {
        std::lock_guard lock(mutex);
        reasons.emplace_back(reason);
    }
    void owner(uint64_t) override {}
    void approval(uint64_t, std::string_view) override {}
    void clipboard_request(uint64_t, bool, const pb::ClipboardMessage &) override {}
    void secure_attention(uint64_t) override {}
    void restore() override {}
    void action(uint64_t, const Action &) override {}
    void file(uint64_t, const pb::FileTransferReport &) override {}
};
struct Events : ServiceEvents {
    std::atomic_uint authorized = 0, released = 0, inputs = 0, changed = 0, session_seconds = 0;
    ServiceResponse dispatch(ConnectionId, pb::ControlMessage command) override {
        require(command.has_display_request());
        pb::ControlMessage response;
        response.mutable_display_status()->set_mode(pb::DISPLAY_MODE_HOST_DISPLAYS);
        auto source = std::make_shared<AgentMedia>();
        auto feed = source->attach(1, false);
        // Deliver immediately after the empty check, before the service
        // has even sent that reply. The worker must observe a single edge.
        feed.take = [read = std::move(feed.take), source, first = true](MediaWake notify) mutable {
            auto result = read(std::move(notify));
            if (std::exchange(first, false)) {
                source->publish(media_record());
                source->publish(media_record());
            }
            return result;
        };
        return {{std::move(response)}, std::move(feed)};
    }
    std::function<void(ApprovalId)> approve;
    void action(ConnectionId, Action action) override {
        if (auto request = std::get_if<Approval>(&action)) {
            require(request->control && request->requester == "Guest");
            approve(request->id);
        }
        if (std::holds_alternative<SignedIn>(action))
            ++authorized;
        if (std::holds_alternative<GamepadActivity>(action))
            ++changed;
    }
    void input(ConnectionId, std::span<const arc::Input>) override { ++inputs; }
    // Simulate an attached console that never confirms shutdown.
    bool shutdown_displays() override { return false; }
    std::atomic_uint deliberate = 0;
    void ending(ConnectionId id, bool lost, Time) override {
        if (!lost)
            ++deliberate;
        release(id);
    }
    void release(ConnectionId) noexcept override { ++released; }
};
// Sends frames that Socket never produces on its own.
struct FrameClient {
    boost::asio::ssl::context context = client_context();
    beast::websocket::stream<boost::asio::ssl::stream<Tcp::socket>, false> stream;
    static boost::asio::ssl::context client_context() {
        boost::asio::ssl::context context(boost::asio::ssl::context::tls_client);
        configure_tls(context);
        return context;
    }
    explicit FrameClient(Tcp::socket tcp) : stream(std::move(tcp), context) {
        stream.next_layer().handshake(boost::asio::ssl::stream_base::client);
        stream.handshake("localhost", "/");
        stream.text(true);
    }
    void send(std::string_view text, bool last = true) {
        stream.write_some(last, boost::asio::buffer(text));
    }
    std::string receive() {
        beast::flat_buffer data;
        stream.read(data);
        return beast::buffers_to_string(data.data());
    }
};
Time exercise(DirectService &service, const PublicKey &host, Events &events, Ends &ends) {
    auto endpoint = service.endpoint();
    boost::asio::io_context io;
    auto dial = [&] {
        Tcp::socket socket(io);
        socket.connect(endpoint);
        return socket;
    };
    auto connect = [&] { return Socket::connect(dial(), "localhost", host.fingerprint(), {}); };
    auto refused = [](Socket &link) {
        try {
            link.receive();
        } catch (const boost::system::system_error &) {
            return;
        }
        throw std::runtime_error("untrusted connection received a reply");
    };
    try {
        Socket::connect(dial(), "localhost", Device::generate().public_key().fingerprint(), {});
        throw std::runtime_error("wrong pin accepted");
    } catch (const ChangedKey &error) {
        require(error.observed == host.fingerprint());
    }
    auto client = Device::generate();
    {
        auto wrong = connect();
        wrong.send(hello(client, "client"));
        wrong.send(sign(Device::generate(), Role::Client, Kind::Offer, sdp('A')));
        refused(wrong);
    }
    {
        auto invalid = connect();
        invalid.send(hello(client, "client"));
        invalid.send(sign(client, Role::Client, Kind::Offer, "a=fingerprint:sha-256 01:AB"));
        refused(invalid);
    }
    for (auto [major, side] :
         {std::pair(arc::protocol_major - 1, "client"), std::pair(arc::protocol_major + 1, "host")}) {
        auto other = connect();
        auto greeting = arc::wire::parse(arc::wire::Link::Direct, hello(client, "client"));
        greeting["protocol_major"] = major;
        other.send(greeting.dump());
        // An offer this large is still on its way when the host knows the version.
        other.send(sign(client, Role::Client, Kind::Offer, sdp('A') + std::string(512 * 1024, 'x')));
        auto bye = arc::wire::parse(arc::wire::Link::Direct, other.receive());
        require(bye.at("type") == "bye" && bye.at("reason") == std::string(side) + "_outdated" &&
                bye.at("message") == "protocol " + std::to_string(major) + ".0 does not match the host's " +
                                         std::to_string(arc::protocol_major) + ".0 (update the " + side +
                                         ")");
        refused(other);
    }
    // A client stalled before TLS and another stalled after upgrading must
    // neither monopolize the worker nor extend their own handshake deadlines.
    auto silent = dial();
    auto idle = connect();
    auto session = [&](char code) {
        auto device = Device::generate();
        auto peer = Peer::host(host);
        auto link = connect();
        link.send(hello(device, "client"));
        link.send(sign(device, Role::Client, Kind::Offer, sdp(code)));
        require(peer.verify(Kind::Answer, link.receive()) == sdp('B'));
        require(peer.verify(Kind::Offer, link.receive()) == sdp('B'));
        link.send(sign(device, Role::Client, Kind::Answer, sdp(code)));
        return link;
    };
    auto exchange = [&](Socket &link, char c) {
        std::string message(75000, c);
        link.send(message);
        require(link.receive() == message);
    };
    {
        auto first = session('A');
        auto second = session('C');
        exchange(first, 'a');
        exchange(second, 'b');
        first.send(R"({"type":"bye","reason":"ended","message":""})");
        second.send(R"({"type":"bye","reason":"connection_lost","message":""})");
        auto deadline = arc::Clock::now() + 3s;
        while (!events.deliberate && arc::Clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        require(events.deliberate == 1);
    }
    refused(idle);
    boost::system::error_code error;
    char byte;
    require(!silent.read_some(boost::asio::buffer(&byte, 1), error) && error);
    auto released = [&](unsigned count) {
        auto until = arc::Clock::now() + 3s;
        while (events.released < count) {
            require(arc::Clock::now() < until);
            std::this_thread::sleep_for(1ms);
        }
    };
    released(6);
    require(events.deliberate == 1);
    // Two refused versions, two rejected offers and two ended sessions
    auto refusal = [](unsigned major) { return arc::refusal(*arc::check_version(major, 0)); };
    require(ends.count(refusal(arc::protocol_major - 1)) == 1 &&
            ends.count(refusal(arc::protocol_major + 1)) == 1 && ends.count("Connection lost") == 3 &&
            ends.count("Client disconnected") == 1);
    {
        auto lost = session('E');
        exchange(lost, 'd');
        // Drop TLS without a Bye. The outstanding read must retire as loss.
    }
    released(7);
    require(events.deliberate == 1);
    auto frames = [&](char code) {
        auto device = Device::generate();
        auto peer = Peer::host(host);
        auto link = std::make_unique<FrameClient>(dial());
        link->send(hello(device, "client"));
        link->send(sign(device, Role::Client, Kind::Offer, sdp(code)));
        require(peer.verify(Kind::Answer, link->receive()) == sdp('B'));
        require(peer.verify(Kind::Offer, link->receive()) == sdp('B'));
        return std::pair(std::move(link), std::move(device));
    };
    {
        auto [link, device] = frames('D');
        std::string_view bye = R"({"type":"bye","reason":"ended","message":""})";
        link->send(bye.substr(0, 15), false);
        // A control frame may interrupt a message and is answered at once.
        bool answered = false;
        link->stream.control_callback([&](beast::websocket::frame_type kind, beast::string_view) {
            answered |= kind == beast::websocket::frame_type::pong;
        });
        link->stream.ping("between");
        require(link->receive() == "idle" && answered);
        link->send(bye.substr(15));
        released(8);
        require(events.deliberate == 2);
    }
    {
        auto [link, device] = frames('E');
        link->send(sign(device, Role::Client, Kind::Answer, sdp('E')));
        // An ordinary WebSocket close without a Bye still counts as loss.
        beast::error_code error;
        link->stream.close(beast::websocket::close_code::normal, error);
        released(9);
        require(events.deliberate == 2);
    }
    events.session_seconds = 2;
    auto last = session('E');
    exchange(last, 'c');
    // Keep the worker waiting for the next WebSocket message at expiry.
    auto bye = arc::wire::parse(arc::wire::Link::Direct, last.receive());
    require(bye.at("type") == "bye" && bye.at("reason") == "time_limit");
    require(events.authorized == 6 && events.changed == 6 && !events.inputs);
    events.session_seconds = 0;
    auto active = session('E');
    exchange(active, 's');
    auto stop = arc::Clock::now();
    service.stop();
    auto shutdown = arc::wire::parse(arc::wire::Link::Direct, active.receive());
    require(shutdown.at("type") == "bye" && shutdown.at("reason") == "shutdown");
    return stop;
}
void parent_test(char *exe) {
    auto signer = std::make_shared<arc::test::TestKey>();
    auto host = platform_device(signer);
    Access store([](auto name, auto password) -> Account {
        require(name == "test" && password == "fixture");
        return {std::string(name), pb::ROLE_OWNER};
    });
    pb::Hello policy;
    policy.add_sign_in_methods(pb::SIGN_IN_METHOD_HOST_ACCOUNT);
    policy.add_sign_in_methods(pb::SIGN_IN_METHOD_ATTENDED_APPROVAL);
    policy.set_gamepad_input(true);
    Events events;
    Ends ends;
    events.audit = &ends;
    events.gamepad_factory = [](Motors notify) { return std::make_unique<TestPad>(std::move(notify)); };
    WorkerBridge bridge(host, store, events);
    DirectService service(bridge, host, "localhost", {boost::asio::ip::address_v4::loopback(), 0}, policy,
                          [&] {
                              Context context{arc::Clock::now(), 100};
                              context.session_seconds = events.session_seconds;
                              return context;
                          },
                          {8, 16, 2s, 100ms});
    events.approve = [&](ApprovalId id) { service.answer(id, Allow{"Guest", true}); };
    Time stop;
    Child peer(exe, "direct", "", "");
    auto loop = std::async(std::launch::async, [&] { service.run(std::move(peer.service)); });
    try {
        stop = exercise(service, host.public_key(), events, ends);
    } catch (...) {
        service.stop();
        loop.get();
        throw;
    }
    require(DirectService::Limits{}.display_restore == 10s);
    loop.get();
    const auto elapsed = arc::Clock::now() - stop;
    require(elapsed >= 95ms && elapsed < 2s);
#ifndef _WIN32
    peer.join();
#endif
    require(events.released == 11 && events.deliberate == 4 && !bridge.running());
}
} // namespace
int main(int argc, char **argv) try {
#ifdef _WIN32
    if (argc == 1 && !is_service())
        return 77;
#else
    std::signal(SIGPIPE, SIG_IGN);
#endif
    if (argc == 1) {
        arc::test::Temp temp;
        {
            arc::log::Writer log(temp.root, "direct");
            parent_test(argv[0]);
        }
        std::string timing;
        for (auto &file : std::filesystem::directory_iterator(temp.root))
            timing += arc::test::read(file.path());
        require(timing.find("accept_to_client_hello_us=") != std::string::npos &&
                timing.find("client_hello_to_tls_us=") != std::string::npos);
        std::cout << "TLS, worker WebSocket, signing, timeout and concurrent sessions passed\n";
        return 0;
    }
#ifdef _WIN32
    auto inherited = arc::ipc::inherited_worker_channel(argc, argv);
    auto &link = *inherited;
    auto setup = arc::unframe<ipc::Controls>(link.receive(deadline()));
    require(setup.messages(0) == "direct");
#else
    Stream link(WorkerChannel::Side::Transport, STDIN_FILENO, STDIN_FILENO);
#endif
    try {
        Transport::run(link, serve, [](std::exception_ptr error) {
            try {
                std::rethrow_exception(error);
            } catch (const std::exception &e) {
                std::cerr << "Rejected peer: " << e.what() << '\n';
            }
        });
    } catch (const std::system_error &error) {
        if (error.code().value() != disconnected)
            throw;
    }
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
