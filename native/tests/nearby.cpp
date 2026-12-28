// SPDX-License-Identifier: MPL-2.0
#include "nearby.hpp"
#include <boost/asio/io_context.hpp>
#include <iostream>
#ifdef __APPLE__
#include <cstdlib>
#include <dns_sd.h>
#include <future>
#include <unistd.h>
#endif

namespace {
using namespace arc::discovery;
using Bytes = std::vector<uint8_t>;
void require(bool ok, const char *what) {
    if (!ok)
        throw std::runtime_error(what);
}
Bytes strings(std::initializer_list<std::string_view> values) {
    Bytes result;
    for (auto value : values) {
        result.push_back(uint8_t(value.size()));
        result.insert(result.end(), value.begin(), value.end());
    }
    return result;
}
Bytes service(uint16_t port, std::initializer_list<std::string_view> name) {
    Bytes result{0, 0, 0, 0, uint8_t(port >> 8), uint8_t(port)};
    auto target = strings(name);
    result.insert(result.end(), target.begin(), target.end());
    return result;
}

void records() {
    auto valid = service(40400, {"DEV", "Local", ""});
    require(location(valid) == Location{"dev.local", 40400}, "service record");
    for (size_t i = 0; i < valid.size(); ++i)
        require(!location(std::span(valid).first(i)), "truncated service record");
    valid.push_back(0);
    require(!location(valid), "bytes after the target");
    for (auto &record : {service(0, {"dev", "local", ""}), service(1, {"local", ""}), service(1, {""}),
                         service(1, {"dev", "example", ""}), service(1, {"a.b", "local", ""}),
                         service(1, {std::string_view("a\0b", 3), "local", ""})})
        require(!location(record), "invalid service record");

    auto fields = strings({"v=2", "ID=ABC", "id=second", "flag", "mac=a=b", ""});
    require(attributes(fields) == Text{{"v", "2"}, {"id", "ABC"}, {"mac", "a=b"}}, "text record");
    require(attributes({}) == Text{}, "empty text record");
    fields.push_back(1);
    require(!attributes(fields) && !attributes(strings({std::string_view("v=\0", 3)})),
            "invalid text record");
}

void directory() {
    using Kind = Change::Kind;
    auto address = [](const char *text) { return ip::make_address(text); };
    const std::array networks{Subnet{address("192.0.2.1"), address("255.255.255.0")},
                              Subnet{address("2001:db8::2"), address("ffff:ffff:ffff:ffff::")}};
    const Text text{{"v", "2"}, {"id", "ABC"}, {"os", "win"}, {"mac", "00:01:02:03:04:05,06:07:08:09:0a:0b"}};
    const Location place{"dev.local", 40400};
    Directory list;
    std::vector<Advertisement> found{{"Dev. 2", {}, {}, {}}};
    auto update = [&] { return list.update(found, networks); };
    require(update().empty(), "name without records");
    found[0].location = place;
    found[0].text = text;
    require(update().empty(), "service without an address");
    found[0].addresses = {address("10.0.0.1"), address("2001:db8::1"), address("fe80::a")};
    auto changes = update();
    require(changes.size() == 1 && changes[0].kind == Kind::Found, "new computer");
    auto &host = changes[0].host;
    require(host.instance == "Dev. 2" && host.hostname == "dev.local" && host.port == 40400 &&
                host.version == 2 && host.key == "ABC" && host.os == OS::Windows &&
                host.adapters.size() == 2 &&
                host.addresses == std::vector<std::string>{"2001:db8::1", "10.0.0.1"},
            "computer details");
    require(update().empty(), "unchanged computer");

    // The same computer on a second network interface.
    found.push_back({"DEV. 2", place, text, {address("192.0.2.2"), address("10.0.0.1")}});
    changes = update();
    require(changes.size() == 1 && changes[0].kind == Kind::Updated &&
                changes[0].host.addresses == std::vector<std::string>{"192.0.2.2", "2001:db8::1", "10.0.0.1"},
            "second interface");
    found.erase(found.begin());
    changes = update();
    require(changes.size() == 1 && changes[0].kind == Kind::Updated && changes[0].host.addresses.size() == 2,
            "first interface gone");
    found[0].addresses.clear();
    changes = update();
    require(changes.size() == 1 && changes[0].kind == Kind::Lost && changes[0].host.instance == "DEV. 2" &&
                update().empty(),
            "computer gone");
}

void wake_datagrams() {
    boost::asio::io_context io;
    auto local = ip::address_v4::loopback();
    ip::udp::socket receiver(io, {local, 0});
    const std::array broadcasts{Broadcast{local, receiver.local_endpoint()}};
    const std::array<std::string, 2> adapters{"00:01:02:03:04:05", "06:07:08:09:0a:0b"};
    try {
        wake(std::array{adapters[0], std::string("invalid")}, broadcasts);
        throw std::runtime_error("invalid MAC accepted");
    } catch (const std::invalid_argument &) {
    }
    require(!receiver.available(), "sent partial list before checking last MAC");
    wake(adapters, broadcasts);
    for (auto &adapter : adapters) {
        std::array<uint8_t, 103> buffer;
        auto size = receiver.receive(boost::asio::buffer(buffer));
        require(std::ranges::equal(std::span(buffer).first(size), magic_packet(parse_mac(adapter))),
                "wake datagram");
    }
}

#ifdef __APPLE__
void events() {
    const Host host{"Desk", "desk.local", 40400, {"192.0.2.2", "10.0.0.1"}, {"00:01:02:03:04:05"},
                    "ABC",  OS::Windows,  2};
    ArcNearby job([&](std::stop_token stop, const Report &report) {
        for (auto kind : {Change::Kind::Found, Change::Kind::Updated, Change::Kind::Lost})
            report({kind, host});
        if (!stop.stop_requested())
            std::abort();
        report({Change::Kind::Found, host});
    });
    struct State {
        ArcNearby *job;
        std::vector<ArcNearbyChange> events;
    } state{&job, {}};
    arc_nearby_run(&job, &state, [](void *raw, ArcNearbyChange kind, const ArcNearbyHost *host) {
        auto &state = *static_cast<State *>(raw);
        state.events.push_back(kind);
        if (host->address_count != 2 || std::string_view(host->addresses[1]) != "10.0.0.1" ||
            host->adapter_count != 1 || std::string_view(host->id) != "ABC" || host->port != 40400 ||
            host->platform != ARC_NEARBY_WINDOWS || !host->has_version || host->version != 2)
            std::abort();
        if (kind == ARC_NEARBY_LOST)
            arc_nearby_stop(state.job);
    });
    require(state.events == std::vector{ARC_NEARBY_FOUND, ARC_NEARBY_UPDATED, ARC_NEARBY_LOST},
            "event sequence");
    auto idle = arc_nearby_create();
    arc_nearby_stop(idle);
    arc_nearby_run(idle, nullptr, [](void *, ArcNearbyChange, const ArcNearbyHost *) { std::abort(); });
    arc_nearby_destroy(idle);
}

// Registers a computer that only programs on this one can find.
class Registration {
    static constexpr auto only_here = kDNSServiceInterfaceIndexLocalOnly;
    DNSServiceRef service, connection;

  public:
    Registration(const std::string &name, const std::string &target, uint16_t port, const Bytes &text) {
        const std::array<uint8_t, 4> address{192, 0, 2, 2};
        DNSRecordRef record;
        require(!DNSServiceCreateConnection(&connection) &&
                    !DNSServiceRegisterRecord(
                        connection, &record, kDNSServiceFlagsUnique, only_here, target.c_str(),
                        kDNSServiceType_A, kDNSServiceClass_IN, uint16_t(address.size()), address.data(), 0,
                        [](DNSServiceRef, DNSRecordRef, DNSServiceFlags, DNSServiceErrorType, void *) {},
                        nullptr),
                "register address");
        require(!DNSServiceRegister(&service, 0, only_here, name.c_str(), "_desktoparc._tcp", "local.",
                                    target.c_str(), htons(port), uint16_t(text.size()), text.data(), nullptr,
                                    nullptr),
                "register service");
    }
    ~Registration() {
        DNSServiceRefDeallocate(service);
        DNSServiceRefDeallocate(connection);
    }
};

void system_service() {
    using namespace std::chrono_literals;
    const auto process = std::to_string(getpid());
    const auto name = "Arc test " + process, target = "arc-test-" + process + ".local";
    std::optional<Registration> registration;
    registration.emplace(name, target, 40400, strings({"id=first"}));
    std::vector<Change> changes;
    std::stop_source stop;
    auto search = std::async(std::launch::async, [&] {
        browse(stop.get_token(), [&](const Change &change) {
            if (change.host.instance != name)
                return;
            changes.push_back(change);
            if (change.kind == Change::Kind::Lost)
                registration.emplace(name, target, 40401, strings({"id=second"}));
            else if (changes.size() == 1)
                registration.reset();
            else
                stop.request_stop();
        });
    });
    auto finished = search.wait_for(10s) == std::future_status::ready;
    stop.request_stop();
    search.get();
    require(finished && changes.size() == 3, "system search");
    using Kind = Change::Kind;
    const Host first{name, target, 40400, {"192.0.2.2"}, {}, "first", {}, {}},
        second{name, target, 40401, {"192.0.2.2"}, {}, "second", {}, {}};
    require(changes[0].kind == Kind::Found && changes[0].host == first, "registered computer");
    require(changes[1].kind == Kind::Lost && changes[1].host.instance == name, "withdrawn computer");
    require(changes[2].kind == Kind::Found && changes[2].host == second, "computer registered again");
}
#endif
} // namespace

int main() try {
    records();
    directory();
    wake_datagrams();
#ifdef __APPLE__
    events();
    system_service();
#endif
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
