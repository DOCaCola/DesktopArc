// SPDX-License-Identifier: MPL-2.0
// Disposable account and host. The owner of the test broker controls restart.
#include "broker_session.hpp"
#include "session_end.hpp"
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <csignal>
#include <iostream>
#include <source_location>

namespace {
using namespace std::chrono_literals;
using namespace arc;
using namespace arc::client;
using broker::Json;

void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("account session check at line " + std::to_string(where.line()));
}

struct Observer final : AccountEvents {
    std::mutex mutex;
    std::condition_variable changed;
    std::string failure;
    std::string client, target;
    unsigned connections = 0;
    bool online = false, signed_out = false;
    explicit Observer(std::string host) : target(std::move(host)) {}
    void connecting() override {}
    void connected(const AccountInfo &info) override {
        std::lock_guard lock(mutex);
        if ((!client.empty() && client != info.device_id) || info.email != "demo@example.test")
            failure = "account identity changed";
        client = info.device_id;
        ++connections;
        changed.notify_all();
    }
    void hosts(const std::vector<AccountHost> &hosts) override {
        std::lock_guard lock(mutex);
        online = std::ranges::any_of(hosts, [&](auto &host) { return host.id == target && host.online; });
        changed.notify_all();
    }
    void removed() override {
        std::lock_guard lock(mutex);
        signed_out = true;
        changed.notify_all();
    }
    void failed(const std::string &message) override {
        std::lock_guard lock(mutex);
        failure = message;
        changed.notify_all();
    }
    template <class Ready> void wait(Ready ready) {
        std::unique_lock lock(mutex);
        check(changed.wait_for(lock, 10s, [&] { return !failure.empty() || ready(); }));
        if (!failure.empty())
            throw std::runtime_error(failure);
    }
};
// Joins the disposable broker with a protocol version that Link never sends.
struct OtherVersion {
    boost::asio::io_context io;
    boost::asio::ssl::context context{boost::asio::ssl::context::tls_client};
    boost::beast::websocket::stream<boost::asio::ssl::stream<boost::asio::ip::tcp::socket>, false> stream;
    OtherVersion(const broker::Address &address, const broker::Profile &profile, unsigned major)
        : stream(broker::connect_tcp(io, address), context) {
        stream.next_layer().handshake(boost::asio::ssl::stream_base::client);
        stream.handshake(address.authority, broker::connect_path);
        stream.text(true);
        auto request = receive();
        check(request.at("type") == "challenge");
        auto proof = profile.authenticate(address, request.at("nonce").get<std::string>());
        proof["protocol_major"] = major;
        stream.write(boost::asio::buffer(proof.dump()));
        check(receive().at("type") == "welcome");
    }
    Json receive() {
        boost::beast::flat_buffer data;
        stream.read(data);
        return wire::parse(wire::Link::FromBroker, boost::beast::buffers_to_string(data.data()));
    }
};
std::string incoming(broker::Link &host, const char *mode) {
    auto message = host.receive();
    check(message.at("type") == "incoming" && message.at("mode") == mode);
    return message.at("session_id").get<std::string>();
}
Json candidate(const char *text) {
    return {{"type", "candidate"}, {"candidate", text}};
}
void send(broker::Link &host, const std::string &id, const char *text) {
    host.send({{"type", "signal"}, {"session_id", id}, {"signal", candidate(text)}});
}
void expect(broker::Link &host, const std::string &id, const Json &expected) {
    auto signal = host.receive();
    check(signal.at("type") == "signal" && signal.at("session_id") == id && signal.at("signal") == expected);
}
void expect(BrokerSession &session, const char *text) {
    check(Json::parse(session.receive({}).value()) == candidate(text));
}
void run(const broker::Address &address, const std::filesystem::path &root, const std::string &proxy) {
    std::string token;
    check(bool(std::getline(std::cin, token)));
    broker::Profile profile{identity::Device::generate(), wire::DeviceRole::Host, "Shared host", "windows"};
    auto id = broker::enroll(address, profile, token).at("device_id").get<std::string>();
    auto host = std::make_unique<broker::Link>(address, profile);
    const auto pin = profile.key.public_key().fingerprint();
    Observer observer(id);
    BrokerRoute route;
    route.address = address;
    auto device = identity::Device::load_or_create(root / "client.key");
    BrokerAccount account(client_profile(device, "Shared client"), route, &observer);
    observer.wait([&] { return observer.connections == 1 && observer.online; });
    auto open = [&](std::stop_token stop = {}) { return account.open(id, pin, {}, Clock::now() + 5s, stop); };
    std::stop_source cancelled;
    cancelled.request_stop();
    try {
        open(cancelled.get_token());
        check(false);
    } catch (const std::runtime_error &error) {
        check(std::string_view(error.what()) == "session stopped");
    }
    for (auto [major, reason] : {std::pair(protocol_major + 1, ARC_CLIENT_OUTDATED),
                                 std::pair(protocol_major - 1, ARC_HOST_OUTDATED)}) {
        OtherVersion other(address, profile, major);
        try {
            open();
            check(false);
        } catch (const SessionEnded &end) {
            check(end.reason == reason);
        }
        // The host's own link takes the place of the other one again.
        host = std::make_unique<broker::Link>(address, profile);
    }
    Json bye = {{"type", "bye"}, {"reason", "ended"}, {"message", ""}};
    {
        auto first = open();
        auto a = incoming(*host, "automatic");
        std::string b;
        {
            account.set_network(broker::Mode::Direct, {});
            auto second = open();
            b = incoming(*host, "direct_only");
            check(a != b && first.options().policy == ice::Policy::Automatic &&
                  second.options().policy == ice::Policy::DirectOnly);
            send(*host, b, "second");
            send(*host, a, "first");
            expect(first, "first");
            expect(second, "second");

            // Move the existing sessions from a direct broker socket to a
            // CONNECT tunnel. The same IDs must still work in both directions.
            account.set_network(broker::Mode::Direct, proxy);
            observer.wait([&] { return observer.connections == 2; });
            first.send(candidate("A").dump());
            second.send(candidate("B").dump());
            expect(*host, a, candidate("A"));
            expect(*host, b, candidate("B"));
            send(*host, b, "B-resumed");
            send(*host, a, "A-resumed");
            expect(second, "B-resumed");
            expect(first, "A-resumed");
            second.finish("ended", true);
        }
        expect(*host, b, bye);
        send(*host, a, "still active");
        expect(first, "still active");
        std::cout << "restart broker" << std::endl;
        std::string response;
        check(bool(std::getline(std::cin, response)) && response == "restarted");
        host = std::make_unique<broker::Link>(address, profile);
        try {
            first.receive({});
            check(false);
        } catch (const BrokerSessionLost &) {
            // The replacement broker has the account but no in-memory sessions.
        }
    }
    observer.wait([&] { return observer.connections >= 3 && observer.online; });
    std::string replacement;
    {
        auto after = open();
        replacement = incoming(*host, "direct_only");
        send(*host, replacement, "after restart");
        expect(after, "after restart");
        after.send(candidate("ack").dump());
        expect(*host, replacement, candidate("ack"));
        after.finish("ended", true);
    }
    expect(*host, replacement, bye);
    account.sign_out();
    observer.wait([&] { return observer.signed_out; });
    std::cout << "Multiplexing, proxy migration, broker restart and sign-out passed" << std::endl;
}
} // namespace
int main(int argc, char **argv) try {
    std::signal(SIGPIPE, SIG_IGN);
    check(argc == 4);
    run(broker::Address::parse(argv[1]), argv[2], argv[3]);
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
