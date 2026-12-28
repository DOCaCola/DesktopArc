// SPDX-License-Identifier: MPL-2.0
#include "broker_ice.hpp"
#include <rtc/candidate.hpp>
#include <stdexcept>
#include <atomic>
#include <thread>
#include <iostream>
using namespace arc::ice;
using namespace std::chrono_literals;
void check(bool value) {
    if (!value)
        throw std::runtime_error("ICE mapping assertion failed");
}
void gathering(Network network, std::string_view mode) {
    auto loopback = ip::address_v4::loopback();
    Options settings{Policy::DirectOnly, ephemeral, "127.0.0.1", {}};
    check(!settings.mapping_gateway);
    for (auto policy : {arc::broker::Mode::Direct, arc::broker::Mode::Automatic, arc::broker::Mode::Relay})
        for (bool enabled : {false, true}) {
            auto options = arc::broker::ice_options({policy, {}, {}, enabled}, host_ports, {});
            check(bool(options.mapping_gateway) == (enabled && policy != arc::broker::Mode::Relay));
        }
    if (mode == "duplicate")
        settings.servers.emplace_back("127.0.0.1", network.discovery.port());
    if (mode == "relay") {
        settings.policy = Policy::RelayOnly;
        settings.servers.emplace_back("127.0.0.1", network.gateway.port(), "fixture", "fixture");
    }
    auto config = settings.configuration();
    if (mode == "relay")
        config.iceServers.clear(); // No allocation in this negative check.
    if (mode == "ipv6")
        config.bindAddress = "::1";
    rtc::PeerConnection connection(config);
    auto channel = connection.createDataChannel("control");
    connection.setLocalDescription(rtc::Description::Type::Offer);
    std::atomic_uint resolutions{};
    auto caller = std::this_thread::get_id();
    LocalCandidates local([&] {
        check(std::this_thread::get_id() != caller);
        ++resolutions;
        if (mode == "unavailable")
            throw std::runtime_error("test gateway unavailable");
        return network;
    });
    auto deadline = std::chrono::steady_clock::now() + 4s;
    auto pause = [&] {
        check(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(2ms);
    };
    uint16_t port = 0;
    unsigned hosts = 0, mapped = 0, done = 0;
    auto send = [&](std::optional<std::string> line) {
        check(!done);
        if (!line) {
            ++done;
            return;
        }
        rtc::Candidate candidate(*line);
        check(candidate.resolve());
        if (candidate.type() == rtc::Candidate::Type::Host) {
            port = candidate.port().value();
            check(port && candidate.address() == config.bindAddress);
            ++hosts;
        } else {
            check(hosts && candidate.type() == rtc::Candidate::Type::ServerReflexive);
            check(candidate.port() == 40999 && candidate.address() == "203.0.113.7");
            if (mode == "gather")
                check(line->ends_with("raddr 127.0.0.1 rport " + std::to_string(port)));
            ++mapped;
        }
    };
    while (!local.poll(connection, send))
        pause();
    check(local.poll(connection, send) && done == 1 && !local.mapping_changed());
    const auto &status = local.mapping_status();
    if (mode == "relay") {
        check(!resolutions && !status && !hosts && !mapped);
        return;
    }
    check(hosts == 1);
    if (mode == "ipv6" || mode == "unavailable") {
        check(!mapped && resolutions == unsigned(mode == "unavailable"));
        check(std::get<std::string>(status.value()) ==
              (mode == "ipv6" ? "no local IPv4 ICE socket to map" : "test gateway unavailable"));
        return;
    }
    check(resolutions == 1 && mapped == 1);
    check(std::get<Lease>(status.value()).local == Endpoint(loopback, port));
    while (!local.mapping_changed())
        pause();
    check(std::get<Lease>(local.mapping_status().value()).external.port() == 41000);
    check(local.poll(connection, send) && mapped == 1 && done == 1);
}

int main(int argc, char **argv) {
    if (argc == 2) {
        auto network = default_network();
        check(network.gateway == Endpoint(ip::make_address_v4(argv[1]), 5351));
        std::cout << "Selected " << network.gateway << std::endl;
        return 0;
    }
    check(argc == 4);
    auto v4 = ip::make_address_v4("192.0.2.5");
    for (auto name : {"bridge100", "bridge110", "vmenet0", "vmnet8", "vboxnet0"})
        check(!usable(Platform::Mac, name, "", v4));
    for (auto name : {"en0", "bridge0", "utun3", "bridgeX"})
        check(usable(Platform::Mac, name, "", v4));
    check(!usable(Platform::Windows, "vEthernet (WSL)", "", v4));
    check(!usable(Platform::Windows, "Ethernet 2", "VirtualBox Host-Only Ethernet Adapter #2", v4));
    check(usable(Platform::Windows, "vEthernet (External)", "", v4));
    for (auto ipText : {"::1", "fc00::a", "fe80::a", "127.0.0.1", "169.254.2.1", "0.0.0.0"})
        check(!usable(Platform::Other, "", "", ip::make_address(ipText)));
    check(usable(Platform::Other, "", "", ip::make_address("2001:db8::1")));
    for (auto ipText :
         {"192.168.1.1", "172.31.0.1", "100.64.0.1", "100.127.255.255", "10.0.1.2", "224.0.0.1"})
        check(!external_address(ip::make_address_v4(ipText)));
    for (auto ipText : {"203.0.113.9", "100.128.0.1"})
        check(external_address(ip::make_address_v4(ipText)));
    auto loopback = ip::address_v4::loopback();
    Endpoint gateway{loopback, uint16_t(std::stoul(argv[1]))};
    std::array<Endpoint, 2> hosts{Endpoint{v4, 40409}, Endpoint{loopback, 40401}};
    auto mode = std::string_view(argv[2]);
    Network network{gateway, {loopback, uint16_t(std::stoul(argv[3]))}};
    if (mode == "gather" || mode == "duplicate" || mode == "ipv6" || mode == "unavailable" ||
        mode == "relay") {
        gathering(network, mode);
        rtc::Cleanup().get();
        return 0;
    }
    if (mode == "cancel" || mode == "cancel-igd") {
        MappingWorker worker([network] { return network; }, {hosts.begin(), hosts.end()});
        std::string command;
        check(bool(std::getline(std::cin, command)) && command == "stop");
        return 0;
    }
    if (mode == "worker" || mode == "permanent" || mode == "foreign") {
        MappingWorker worker([network] { return network; }, {hosts.begin(), hosts.end()});
        auto next = [&]() {
            auto stop = std::chrono::steady_clock::now() + 4s;
            while (std::chrono::steady_clock::now() < stop) {
                if (auto result = worker.poll())
                    return *result;
                std::this_thread::sleep_for(5ms);
            }
            throw std::runtime_error("mapping worker timeout");
        };
        auto result = next();
        if (mode == "foreign") {
            check(std::get<std::string>(result).find("foreign IGD resource") != std::string::npos);
            return 0;
        }
        auto lease = std::get<Lease>(result);
        check(lease.local == hosts[1] && lease.external.port() == 40999);
        if (mode == "worker") {
            auto renewed = std::get<Lease>(next());
            check(renewed.external.port() == 41000 && renewed.renew_at > lease.renew_at);
        } else
            check(lease.renew_at == Time::max() && lease.protocol == Protocol::Upnp);
        return 0;
    }
    auto expected = mode == "pcp" ? Protocol::PCP : mode == "pmp" ? Protocol::NatPmp : Protocol::Upnp;
    auto start = std::chrono::steady_clock::now();
    Mapping mapping(network, hosts);
    Lease lease = mapping.lease();
    check(lease.local == hosts[1] && lease.protocol == expected);
    check(lease.external == Endpoint(ip::make_address_v4("203.0.113.7"), 40999));
    auto delay = mode == "igd" ? 300s : 150s;
    check(lease.renew_at >= start + delay && lease.renew_at <= std::chrono::steady_clock::now() + delay);
    rtc::Candidate candidate(lease.candidate());
    check(candidate.resolve() && candidate.type() == rtc::Candidate::Type::ServerReflexive &&
          candidate.port() == 40999 && candidate.address() == "203.0.113.7");
    if (mode == "igd") {
        auto renewed = mapping.renew();
        check(renewed.external == Endpoint(ip::make_address_v4("203.0.113.8"), 40999));
    } else {
        check(mapping.renew().external.port() == 41000);
        check(mapping.renew().external.port() == 41000);
    }
    if (expected == Protocol::PCP)
        mapping.remove();
    // NAT-PMP checks teardown on scope exit.
}
