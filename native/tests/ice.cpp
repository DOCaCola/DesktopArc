// SPDX-License-Identifier: MPL-2.0
#include "ice.hpp"
#include "portmap.hpp"
#include <chrono>
#include <iostream>
#include <thread>

namespace {
using namespace arc::ice;
using namespace std::chrono_literals;
void check(bool valid, const char *why) {
    if (!valid)
        throw std::runtime_error(why);
}
template <typename F> void reject(F attempt) {
    try {
        attempt();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("invalid ICE input accepted");
}
void filter(const std::string &address) {
    Options automatic{Policy::Automatic, ephemeral, {}, {}};
    auto snapshot = automatic.configuration();
    check(snapshot.hostAddresses.has_value(), "automatic gathering needs an interface snapshot");
    for (const auto &host : *snapshot.hostAddresses)
        check(usable(Platform::Other, {}, {}, ip::make_address(host)), "unusable host interface");

    // Exercise the fork with a real, explicitly bound socket. Neither SDP
    // nor the trickle list can expose a host excluded by the allowlist.
    for (bool allowed : {false, true}) {
        auto config = Options{Policy::DirectOnly, ephemeral, address, {}}.configuration();
        config.hostAddresses.emplace();
        if (allowed)
            config.hostAddresses->push_back(address);
        rtc::PeerConnection connection(config);
        auto channel = connection.createDataChannel("control");
        connection.setLocalDescription(rtc::Description::Type::Offer);
        auto deadline = std::chrono::steady_clock::now() + 5s;
        LocalCandidates local;
        unsigned count = 0;
        auto publish = [&](std::optional<std::string> line) { count += line.has_value(); };
        while (!local.poll(connection, publish)) {
            check(std::chrono::steady_clock::now() < deadline, "interface filter timeout");
            std::this_thread::sleep_for(2ms);
        }
        check(count == unsigned(allowed) && connection.localDescription()->candidates().size() == count,
              "ICE interface filter");
        connection.close();
    }
}
void exercise(const std::string &address, uint16_t server, uint16_t port, const std::string &external) {
    const rtc::IceServer stun(address, server), turn(address, server, "user", "password");
    Options options{Policy::Automatic, ephemeral, address, {stun, turn}};
    auto config = options.configuration();
    check(config.iceTransportPolicy == rtc::TransportPolicy::All && config.iceServers.size() == 2,
          "automatic gathering");
    options.policy = Policy::RelayOnly;
    config = options.configuration();
    check(config.iceTransportPolicy == rtc::TransportPolicy::Relay && config.iceServers.size() == 1 &&
              config.iceServers.front().type == rtc::IceServer::Type::Turn,
          "relay-only gathering");
    reject([&] { Options{Policy::RelayOnly, ephemeral, address, {stun}}.configuration(); });
    reject([&] { Options{Policy::Automatic, {5, 4}, address, {}}.configuration(); });
    reject([&] { Options{Policy::Automatic, {0, 3}, address, {}}.configuration(); });

    options.ports = {port, port};
    options.policy = Policy::DirectOnly;
    config = options.configuration();
    check(config.iceTransportPolicy == rtc::TransportPolicy::All && config.iceServers.size() == 1 &&
              config.iceServers.front().type == rtc::IceServer::Type::Stun,
          "direct-only gathering");
    rtc::PeerConnection connection(config);
    RemoteCandidates early(connection);
    reject([&] { early.receive(std::string(4097, 'x')); });
    early.receive(std::nullopt);
    reject([&] { early.receive("candidate:1 1 UDP 42 127.0.0.1 40401 typ host"); });
    RemoteCandidates batch(connection);
    for (unsigned i = 0; i < 256; ++i)
        batch.receive("candidate:1 1 UDP 42 127.0.0.1 40401 typ host");
    reject([&] { batch.receive("candidate:2 1 UDP 42 127.0.0.1 40402 typ host"); });
    auto channel = connection.createDataChannel("control");
    connection.setLocalDescription(rtc::Description::Type::Offer);
    LocalCandidates local;
    unsigned hosts = 0, mapped = 0, complete = 0;
    auto publish = [&](std::optional<std::string> line) {
        if (!line) {
            ++complete;
            return;
        }
        check(!complete, "candidate after end");
        rtc::Candidate candidate(*line);
        check(candidate.resolve(), "unresolved numeric candidate");
        if (candidate.type() == rtc::Candidate::Type::Host) {
            check(candidate.address() == address && candidate.port() == port, "wrong local address or port");
            ++hosts;
        } else {
            check(candidate.type() == rtc::Candidate::Type::ServerReflexive && candidate.address() == external &&
                      candidate.port() == 44444, "wrong reflexive address or port");
            ++mapped;
        }
    };
    auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!local.poll(connection, publish)) {
        check(std::chrono::steady_clock::now() < deadline, "ICE gathering timeout");
        std::this_thread::sleep_for(2ms);
    }
    check(local.poll(connection, publish) && hosts == 1 && mapped == 1 && complete == 1,
          "expected one local and one mapped candidate");
    connection.close();
}
} // namespace
int main(int argc, char **argv) try {
    check(argc == 5, "expected address, server port, host port, mapped address");
    filter(argv[1]);
    exercise(argv[1], std::stoi(argv[2]), std::stoi(argv[3]), argv[4]);
    rtc::Cleanup().get();
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
