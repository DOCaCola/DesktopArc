// SPDX-License-Identifier: MPL-2.0
#include <boost/asio/ip/udp.hpp>
#include <juice/juice.h>
#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <sstream>
#include <thread>

namespace {
using namespace std::chrono_literals;
using boost::asio::ip::udp;
using boost::asio::buffer;
const auto loopback = boost::asio::ip::address_v4::loopback();

void check(bool ok, const char *why) {
    if (!ok)
        throw std::runtime_error(why);
}

struct Peer {
    std::atomic<int> received{0};
    std::unique_ptr<juice_agent_t, decltype(&juice_destroy)> agent{nullptr, juice_destroy};

    Peer() {
        juice_config_t config{};
        config.bind_address = "127.0.0.1";
        config.user_ptr = this;
        config.cb_recv = [](juice_agent_t *, const char *data, size_t size, void *user) {
            if (size == 1 && *data == 'K')
                ++static_cast<Peer *>(user)->received;
        };
        agent.reset(juice_create(&config));
        check(bool(agent), "ICE agent");
    }

    udp::endpoint endpoint;
    std::string gather() {
        check(!juice_gather_candidates(agent.get()), "gather");
        char sdp[JUICE_MAX_SDP_STRING_LEN];
        check(!juice_get_local_description(agent.get(), sdp, sizeof(sdp)), "local SDP");
        std::istringstream input(sdp);
        std::string line, credentials;
        while (std::getline(input, line)) {
            if (line.starts_with("a=ice-"))
                credentials += line + "\n";
            if (line.starts_with("a=candidate:")) {
                std::istringstream fields(line);
                std::string field;
                unsigned short port;
                for (int i = 0; i < 5; ++i)
                    fields >> field;
                check(field == "127.0.0.1" && (fields >> port), "loopback candidate");
                endpoint = {loopback, port};
            }
        }
        check(endpoint.port() != 0, "missing candidate");
        return credentials;
    }

    void remote(const std::string &sdp) {
        check(!juice_set_remote_description(agent.get(), sdp.c_str()), "remote SDP");
    }

    bool selected(const udp::endpoint &remote) const {
        char local[JUICE_MAX_ADDRESS_STRING_LEN], other[JUICE_MAX_ADDRESS_STRING_LEN];
        return juice_get_state(agent.get()) == JUICE_STATE_COMPLETED &&
               !juice_get_selected_addresses(agent.get(), local, sizeof(local), other, sizeof(other)) &&
               other == "127.0.0.1:" + std::to_string(remote.port());
    }
};

// Each socket represents one route between the same two ICE agents. Dropping
// packets on the preferred route leaves a real check outstanding on both ends.
enum class Route { Delayed, Trickled };

void exercise(Route route) {
    boost::asio::io_context context;
    udp::socket direct(context, {loopback, 0}), relay(context, {loopback, 0});
    auto host = "a=candidate:1 1 UDP 2120000000 127.0.0.1 " +
                std::to_string(direct.local_endpoint().port()) + " typ host";
    auto fallback = "a=candidate:2 1 UDP 1000 127.0.0.1 " +
                    std::to_string(relay.local_endpoint().port()) + " typ relay raddr 127.0.0.1 rport 1234";
    auto candidates = (route == Route::Delayed ? host + "\r\n" : "") + fallback + "\r\n";
    Peer a, b;
    b.remote(a.gather() + candidates);
    a.remote(b.gather() + candidates);

    bool available = false;
    auto pump = [&](udp::socket &path) {
        while (path.available()) {
            char data[4096];
            udp::endpoint sender;
            auto size = path.receive_from(buffer(data), sender);
            check(sender == a.endpoint || sender == b.endpoint, "unexpected sender");
            if (&path != &direct || available)
                path.send_to(buffer(data, size), sender == a.endpoint ? b.endpoint : a.endpoint);
        }
    };
    auto until = [&](auto done, const char *why) {
        // Select the working relay promptly, then switch to the direct route when it answers.
        auto deadline = std::chrono::steady_clock::now() + 1500ms;
        while (!done()) {
            check(std::chrono::steady_clock::now() < deadline, why);
            pump(direct);
            pump(relay);
            std::this_thread::sleep_for(1ms);
        }
    };
    auto exchange = [&](udp::endpoint path, int count) {
        until([&] { return a.selected(path) && b.selected(path); },
              count == 1 ? "working route blocked" : "better route ignored");
        for (auto *peer : {&a, &b})
            check(!juice_send(peer->agent.get(), "K", 1), "application send");
        until([&] { return a.received == count && b.received == count; }, "missing data");
    };

    exchange(relay.local_endpoint(), 1);
    available = true;
    if (route == Route::Trickled)
        for (auto *peer : {&a, &b})
            check(!juice_add_remote_candidate(peer->agent.get(), host.c_str()), "late candidate");
    exchange(direct.local_endpoint(), 2);
}
} // namespace

int main() try {
    exercise(Route::Delayed);
    exercise(Route::Trickled);
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
