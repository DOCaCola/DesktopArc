// SPDX-License-Identifier: MPL-2.0
#include "worker_fixture.hpp"

namespace {
using namespace worker_test;
std::string fingerprint(char tail) {
    std::string result = "sha-256 01";
    for (unsigned i = 1; i < 32; ++i)
        result += ":AB";
    result.back() = tail;
    return result;
}
Proof description(Role role) {
    return Proof::description(role, "a=fingerprint:" + fingerprint(role == Role::Host ? 'C' : 'B'));
}

#ifndef _WIN32
void stalled_frame() {
    for (size_t count : {1u, 3u, 4u, 5u}) {
        int fds[2];
        require(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        Stream receiver(WorkerChannel::Side::Service, fds[0], fds[0]);
        Stream writer(WorkerChannel::Side::Transport, fds[1], fds[1]);
        writer.write(std::span<const char>("\x02\0\0\0xy", count), deadline());
        try {
            receiver.receive_next(20ms);
            throw std::runtime_error("accepted a partial worker message");
        } catch (const std::system_error &error) {
            require(error.code().value() == ETIMEDOUT);
        }
    }
}
#endif

void transport(WorkerChannel &link, std::string_view mode, std::string client_proof, PublicKey host) {
    auto receive = [&] { return arc::unframe<ipc::Reply>(link.receive(deadline())); };
    auto event = receive();
    require(event.has_permit() && event.header().version() == 1 && event.header().generation() != 0 &&
            event.header().connection() != 0 && !event.header().request() &&
            event.permit().negotiation() == 1);
#ifndef _WIN32
    if (mode == "truncated" || mode == "oversized") {
        uint32_t length = mode == "truncated" ? 8 : arc::ipc::worker_request_limit;
        std::string bytes(4, '\0');
        for (size_t i = 0; i < bytes.size(); ++i)
            bytes[i] = char(length >> (8 * i));
        if (mode == "truncated")
            bytes += 'x';
        static_cast<Stream &>(link).write(bytes, deadline());
        return;
    }
#endif
    uint64_t count = 0;
    auto send = [&](ipc::Request &command) {
        *command.mutable_header() = event.header();
        command.mutable_header()->set_request(++count);
        if (mode == "stale")
            command.mutable_header()->set_generation(event.header().generation() - 1);
        link.send(arc::frame(command), deadline());
    };
    auto ask = [&](ipc::Request &command) {
        send(command);
        auto reply = receive();
        require(reply.header().SerializeAsString() == command.header().SerializeAsString());
        return reply;
    };
    auto answer = [&] {
        ipc::Request request;
        auto proof = request.mutable_answer();
        proof->set_negotiation(event.permit().negotiation());
        proof->set_peer_fingerprint(fingerprint('B'));
        proof->set_local_fingerprint(fingerprint('C'));
        proof->set_peer_signature(client_proof);
        if (mode == "stale") {
            send(request);
            return;
        }
        auto decision = ask(request);
        require(host.verify(description(Role::Host), decision.answer_signature()));
    };
    answer();
    if (mode == "stale")
        return;
    auto control = [&](const pb::ControlMessage &message) {
        ipc::Request request;
        request.set_control(message.SerializeAsString());
        return ask(request).control();
    };
    pb::ControlMessage hello, login, result;
    hello.mutable_hello()->set_protocol_major(arc::protocol_major);
    require(control(hello).messages_size() == 2);
    auto account = login.mutable_sign_in()->mutable_host_account();
    account->set_user_name("test");
    account->set_password("fixture");
    auto reply = control(login);
    require(reply.messages_size() > 0 && result.ParseFromString(reply.messages(0)) &&
            result.sign_in_result().success());
    ipc::Request input;
    auto key = arc::Input{4, 1, 1, 1, 20, 30, 1, 0, 42}.encode();
    input.set_input(key.data(), key.size());
    require(ask(input).accepted());
    if (mode == "exit")
        return;
    if (mode == "timeout") {
        // Wait until the service times out and revokes this live grant.
        try {
            receive();
        } catch (const std::system_error &error) {
            require(error.code().value() == disconnected);
            return;
        }
        throw std::runtime_error("service did not revoke timed out connection");
    }
    auto next = receive();
    require(next.header().SerializeAsString() == event.header().SerializeAsString() &&
            next.permit().negotiation() == 2);
    event = std::move(next);
    answer();
    ipc::Request close;
    close.mutable_close();
    require(ask(close).has_closed());
}
struct Events : ServiceEvents {
    unsigned signed_in = 0, released = 0, inputs = 0;
    ServiceResponse dispatch(ConnectionId, pb::ControlMessage) override {
        throw std::runtime_error("unexpected control request");
    }
    void action(ConnectionId, Action action) override {
        if (std::holds_alternative<SignedIn>(action))
            ++signed_in;
    }
    void input(ConnectionId, std::span<const arc::Input> input) override {
        require(input.size() == 1 && input.front().sequence == 42);
        ++inputs;
    }
    void release(ConnectionId) noexcept override { ++released; }
};
void parent(char *exe) {
    auto signer = std::make_shared<arc::test::TestKey>();
    auto host = platform_device(signer), client = Device::generate();
    Access store([](auto name, auto password) -> Account {
        require(name == "test" && password == "fixture");
        return {std::string(name), pb::ROLE_OWNER};
    });
    pb::Hello policy;
    policy.add_sign_in_methods(pb::SIGN_IN_METHOD_HOST_ACCOUNT);
    Events events;
    WorkerBridge bridge(host, store, events);
    auto dispatch = [&] { bridge.dispatch(deadline(), [] { return Context{arc::Clock::now(), 100}; }); };
    std::optional<WorkerConnection> old;
    unsigned count = 0, grants = 0;
    for (std::string mode : {"exit", "stale",
#ifndef _WIN32
                             "truncated", "oversized", "timeout",
#endif
                             "success"}) {
        Child peer(exe, mode, client.sign(description(Role::Client)), host.public_key().encode());
        bridge.start(std::move(peer.service));
        auto active = bridge.open(client.public_key(), policy, {}, deadline());
        require(active.generation == ++count && active.id == 1);
        if (old) {
            bool refused = false;
            try {
                bridge.renegotiate(*old, deadline());
            } catch (const std::invalid_argument &) {
                refused = true;
            }
            require(refused && bridge.running());
        }
        old = active;
        bridge.select_displays(active, std::array<uint8_t, 1>{1});
        auto before = signer->calls.load();
        if (mode == "exit" || mode == "timeout" || mode == "success") {
            for (int i = 0; i < 4; i++)
                dispatch();
            ++grants;
            require(signer->calls == before + 1 && events.signed_in == grants && events.inputs == grants);
        }
        if (mode == "success") {
            bridge.renegotiate(active, deadline());
            dispatch();
            dispatch();
            require(signer->calls == before + 2 && events.inputs == grants);
            peer.join();
            bridge.stop();
        } else {
            auto calls = signer->calls.load();
            try {
                if (mode == "timeout")
                    bridge.dispatch(arc::Clock::now() + 50ms, [] { return Context{arc::Clock::now(), 100}; });
                else
                    dispatch();
                throw std::runtime_error("worker fault was accepted");
            } catch (const std::length_error &) {
                require(mode == "oversized");
            } catch (const std::invalid_argument &) {
                require(mode == "stale");
            } catch (const std::system_error &error) {
                if (mode == "timeout")
                    require(error.code().value() == ETIMEDOUT);
                else
                    require((mode == "exit" || mode == "truncated") && error.code().value() == disconnected);
            }
            require(signer->calls == calls);
        }
#ifdef _WIN32
        // Closing the job revokes a faulting worker immediately. Wait for
        // graceful exit only after a normal close or self-initiated exit.
        if (mode == "exit")
            peer.join();
#else
        if (mode != "success")
            peer.join();
#endif
        require(!bridge.running() && events.released == count);
    }
}
} // namespace
int main(int argc, char **argv) try {
#ifdef _WIN32
    if (argc > 1) {
        auto link = arc::ipc::inherited_worker_channel(argc, argv);
        auto setup = arc::unframe<ipc::Controls>(link->receive(deadline()));
        require(setup.messages_size() == 3);
        transport(*link, setup.messages(0), setup.messages(1), PublicKey::parse(setup.messages(2)));
        return 0;
    }
    if (!is_service())
        return 77;
    parent(argv[0]);
#else
    std::signal(SIGPIPE, SIG_IGN);
    if (argc == 4) {
        Stream link(WorkerChannel::Side::Transport, STDIN_FILENO, STDIN_FILENO);
        transport(link, argv[1], argv[2], PublicKey::parse(argv[3]));
    } else {
        stalled_frame();
        parent(argv[0]);
    }
#endif
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
