// SPDX-License-Identifier: MPL-2.0
#include "mdns.hpp"
#include "nearby_bridge.hpp"
#include <boost/asio/io_context.hpp>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>

namespace {
using namespace arc::discovery;
using namespace std::chrono_literals;
namespace net = boost::asio;
void require(bool ok, const char *what) {
    if (!ok)
        throw std::runtime_error(what);
}
void append(Datagram &packet, const Datagram &bytes) {
    packet.insert(packet.end(), bytes.begin(), bytes.end());
}
void label(Datagram &bytes, std::string_view value) {
    bytes.push_back(uint8_t(value.size()));
    bytes.insert(bytes.end(), value.begin(), value.end());
}
Datagram name(std::initializer_list<std::string_view> labels) {
    Datagram result;
    for (auto part : labels)
        label(result, part);
    result.push_back(0);
    return result;
}
const auto service = name({"_desktoparc", "_tcp", "local"});
const auto instance = name({"Dev. 2", "_desktoparc", "_tcp", "local"});
const auto target = name({"DEV", "LOCAL"});
const auto host = name({"dev", "local"});
void record(Datagram &packet, const Datagram &owner, uint8_t type, const Datagram &body, uint8_t ttl = 120) {
    append(packet, owner);
    append(packet, {0, type, 128, 1, 0, 0, 0, ttl, uint8_t(body.size() >> 8), uint8_t(body.size())});
    append(packet, body);
}
Datagram listing(uint8_t ttl = 120) {
    Datagram packet{0, 0, 132, 0, 0, 0, 0, 1, 0, 0, 0, 0};
    Datagram value;
    label(value, "Dev. 2");
    append(value, {192, 12});
    record(packet, service, 12, value, ttl);
    return packet;
}
Datagram details(bool addresses) {
    Datagram packet{0, 0, 132, 0, 0, 0, 0, 1, 0, 0, 0, 1};
    Datagram value{0, 0, 0, 0, 157, 208};
    append(value, target);
    record(packet, instance, 33, value);
    Datagram fields;
    for (auto text : {"v=2", "id=ABC", "os=win", "mac=00:01:02:03:04:05,06:07:08:09:0a:0b"})
        label(fields, text);
    record(packet, {192, 12}, 16, fields);
    if (addresses) {
        packet[11] += 5;
        record(packet, target, 1, {10, 0, 0, 1});
        record(packet, host, 1, {192, 0, 2, 2});
        record(packet, host, 1, {192, 0, 2, 2});
        for (auto text : {"fe80::a", "2001:db8::1"}) {
            auto bytes = ip::make_address_v6(text).to_bytes();
            record(packet, host, 28, Datagram(bytes.begin(), bytes.end()));
        }
    }
    return packet;
}
Datagram questions(const Datagram &owner, std::initializer_list<uint8_t> types) {
    Datagram packet(12);
    packet[5] = uint8_t(types.size());
    for (auto type : types) {
        append(packet, owner);
        append(packet, {0, type, 0x80, 1});
    }
    return packet;
}

void parse() {
    Answers answers;
    require(Answers::question() == questions(service, {12}), "PTR question");
    require(!answers.add(Answers::question()) && answers.add(listing(0)) && answers.missing().empty(),
            "ignore queries and goodbyes");
    require(answers.add(listing()), "compressed PTR");
    auto missing = std::vector<Datagram>{questions(instance, {33, 16})};
    require(answers.missing() == missing && answers.hosts({}).empty(), "service questions");
    auto reply = details(true);
    for (size_t i = 0; i < reply.size(); ++i)
        require(!answers.add(std::span(reply).first(i)), "truncated answer");
    auto loop = listing();
    loop.back() = uint8_t(loop.size() - 2);
    require(!answers.add(loop) && answers.missing() == missing, "partial answer changed state");
    require(answers.add(details(false)), "SRV and TXT");
    require(answers.missing() == std::vector<Datagram>{questions(host, {1, 28})}, "address questions");
    auto resolved = answers.hosts({}).at(0);
    require(resolved.hostname == "dev.local" && resolved.port == 40400 && resolved.instance == "Dev. 2" &&
                resolved.version == 2 && resolved.key == "ABC" && resolved.os == OS::Windows &&
                resolved.adapters.size() == 2 && resolved.addresses.empty(),
            "service record");
    require(answers.add(reply) && answers.missing().empty(), "additional records");
    std::array subnets{Subnet{ip::make_address("192.0.2.1"), ip::make_address("255.255.255.0")},
                       Subnet{ip::make_address("2001:db8::2"), ip::make_address("ffff:ffff:ffff:ffff::")}};
    require(answers.hosts(subnets).at(0).addresses ==
                std::vector<std::string>{"192.0.2.2", "2001:db8::1", "10.0.0.1"},
            "subnet preference");
}

void datagrams() {
    net::io_context io;
    auto local = ip::address_v4::loopback();
    ip::udp::socket responder(io, Endpoint(local, 0));
    Network network;
    network.queries.push_back({local, responder.local_endpoint()});
    auto client = std::async(std::launch::async, [&] { return query(network, {}); });
    Endpoint from;
    auto read = [&] {
        Datagram buffer(packet_limit);
        auto count = responder.receive_from(net::buffer(buffer), from);
        buffer.resize(count);
        return buffer;
    };
    require(read() == questions(service, {12}), "initial query");
    auto peer = from;
    responder.send_to(net::buffer(listing()), peer);
    require(read() == questions(instance, {33, 16}) && peer == from, "follow-up socket");
    responder.send_to(net::buffer(details(true)), peer);
    auto hosts = client.get();
    require(hosts.size() == 1 && hosts.front().addresses.size() == 3, "UDP answer");

    // Windows DNS-SD can return the service in one answer without its addresses.
    auto second = std::async(std::launch::async, [&] { return query(network, {}); });
    require(read() == questions(service, {12}), "second PTR question");
    peer = from;
    auto bundled = details(false);
    bundled[7] = 3;
    bundled[11] = 0;
    record(bundled, service, 12, instance);
    responder.send_to(net::buffer(bundled), peer);
    require(read() == questions(host, {1, 28}) && peer == from, "missing address follow-up");
    Datagram address{0, 0, 132, 0, 0, 0, 0, 1, 0, 0, 0, 0};
    record(address, target, 1, {192, 0, 2, 2});
    responder.send_to(net::buffer(address), peer);
    hosts = second.get();
    require(hosts.size() == 1 && hosts.front().addresses == std::vector<std::string>{"192.0.2.2"},
            "separate address response");

    std::stop_source stop;
    auto pending = std::async(std::launch::async, [&] { return query(network, stop.get_token()); });
    require(read() == questions(service, {12}), "cancellable query");
    stop.request_stop();
    require(pending.wait_for(500ms) == std::future_status::ready && pending.get().empty(), "cancel receive");

    network.broadcasts.push_back({local, responder.local_endpoint()});
    auto macs = hosts.front().adapters;
    try {
        wake(std::array{macs.front(), std::string("invalid")}, network.broadcasts);
        throw std::runtime_error("invalid MAC accepted");
    } catch (const std::invalid_argument &) {
    }
    require(!responder.available(), "sent partial list before checking last MAC");
    wake(macs, network.broadcasts);
    for (auto &mac : macs) {
        auto expected = magic_packet(parse_mac(mac));
        require(read() == Datagram(expected.begin(), expected.end()), "wake datagram");
    }
}
void events() {
    struct State {
        unsigned round = 0;
        std::vector<ArcNearbyChange> events;
        ArcNearby *job = nullptr;
    } state;
    ArcNearby job(
        [&](std::stop_token) {
            ++state.round;
            Answers data;
            if (state.round <= 2) {
                data.add(listing());
                data.add(details(state.round == 2));
            }
            return data.hosts({});
        },
        1ms);
    state.job = &job;
    arc_nearby_run(&job, &state, [](void *raw, ArcNearbyChange kind, const ArcNearbyHost *host) {
        auto &s = *static_cast<State *>(raw);
        s.events.push_back(kind);
        if (kind == ARC_NEARBY_LOST) {
            if (host->address_count != 3 || host->adapter_count != 2 || std::string_view(host->id) != "ABC")
                std::abort();
            arc_nearby_stop(s.job);
        }
    });
    require(state.round == 5 &&
                state.events == std::vector{ARC_NEARBY_FOUND, ARC_NEARBY_UPDATED, ARC_NEARBY_LOST},
            "event sequence");
    auto idle = arc_nearby_create();
    arc_nearby_stop(idle);
    arc_nearby_run(idle, nullptr, [](void *, ArcNearbyChange, const ArcNearbyHost *) { std::abort(); });
    arc_nearby_destroy(idle);
}
} // namespace

int main(int argc, char **argv) try {
    if (argc == 3 && std::string_view(argv[1]) == "--corpus") {
        auto write = [&](const char *name, const Datagram &bytes) {
            std::ofstream out(std::filesystem::path(argv[2]) / name, std::ios::binary);
            out.write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
            out.close();
            require(bool(out), "write discovery corpus");
        };
        write("listing", listing());
        write("goodbye", listing(0));
        write("details", details(false));
        write("addresses", details(true));
        return 0;
    }
    require(argc == 1, "usage: nearby-test [--corpus DIRECTORY]");
    parse();
    datagrams();
    events();
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
