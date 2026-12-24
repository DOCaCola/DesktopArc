// SPDX-License-Identifier: MPL-2.0
#include "ice.hpp"
#include "portmap.hpp"
#include <chrono>
#include <iostream>
#include <set>
#include <sstream>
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
using Hosts = std::set<std::string>;

Hosts gather(const rtc::Configuration &config) {
    rtc::PeerConnection connection(config);
    auto channel = connection.createDataChannel("control");
    connection.setLocalDescription(rtc::Description::Type::Offer);
    auto deadline = std::chrono::steady_clock::now() + 5s;
    LocalCandidates local;
    Hosts trickled;
    unsigned ended = 0;
    std::optional<uint16_t> port;
    auto record = [&](Hosts &hosts, rtc::Candidate candidate) {
        check(candidate.type() == rtc::Candidate::Type::Host &&
                  candidate.transportType() == rtc::Candidate::TransportType::Udp && candidate.resolve(),
              "expected numeric UDP host");
        if (!port)
            port = candidate.port();
        check(port.value() && candidate.port() == port, "inconsistent host socket port");
        check(hosts.insert(candidate.address().value()).second, "duplicate host candidate");
    };
    auto publish = [&](std::optional<std::string> line) {
        check(!ended, "candidate after end");
        if (line)
            record(trickled, rtc::Candidate(*line));
        else
            ++ended;
    };
    while (!local.poll(connection, publish)) {
        check(std::chrono::steady_clock::now() < deadline, "interface filter timeout");
        std::this_thread::sleep_for(2ms);
    }
    check(ended == 1 && local.poll(connection, publish), "missing end of candidates");
    Hosts described;
    auto description = connection.localDescription().value();
    for (auto &candidate : description.candidates())
        record(described, candidate);
    check(trickled == described, "different trickle and SDP hosts");
    connection.close();
    return described;
}

// The Linux path harness changes isolated interfaces between generations.
void interfaces() {
    Options automatic{Policy::Automatic, host_ports, {}, {}};
    std::string request;
    while (std::getline(std::cin, request)) {
        std::istringstream input(request);
        std::string mode, address;
        input >> mode;
        Hosts expected;
        while (input >> address)
            expected.insert(address);
        auto config = automatic.configuration();
        auto &snapshot = config.hostAddresses.value();
        if (mode == "select")
            snapshot.assign(expected.begin(), expected.end());
        else
            check(mode == "automatic" && Hosts(snapshot.begin(), snapshot.end()) == expected,
                  "unexpected interface snapshot");
        auto published = gather(config);
        if (published != expected) {
            for (auto &host : published)
                std::cerr << "gathered " << host << '\n';
            throw std::runtime_error("unexpected ICE hosts for " + request);
        }
        std::cout << "ok" << std::endl;
    }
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
        check(gather(config) == (allowed ? Hosts{address} : Hosts{}), "ICE interface filter");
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
    if (argc == 2 && std::string_view(argv[1]) == "interfaces") {
        interfaces();
    } else {
        check(argc == 5, "expected address, server port, host port, mapped address");
        filter(argv[1]);
        exercise(argv[1], std::stoi(argv[2]), std::stoi(argv[3]), argv[4]);
    }
    rtc::Cleanup().get();
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
