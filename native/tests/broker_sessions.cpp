// SPDX-License-Identifier: MPL-2.0
#include "broker_sessions.hpp"
#include <future>
#include <iostream>
#include <set>
#include <thread>

using namespace arc::direct;
using namespace std::chrono_literals;
using arc::wire::Json;
namespace {
void check(bool valid) {
    if (!valid)
        throw std::runtime_error("broker queue test failed");
}
Json incoming(const std::string &id) {
    return {{"session_id", id}, {"client", {{"key", "key"}, {"account_name", "name"}}}};
}
auto settings() { return arc::broker::Settings{arc::broker::Mode::Direct, {}, {}, false}; }
void limits() {
    BrokerSessions routes;
    std::vector<std::function<void()>> jobs;
    auto launch = [&](auto job) { jobs.push_back(std::move(job)); };
    for (unsigned index = 0; index < 9; ++index) {
        auto error = routes.incoming(incoming(std::to_string(index)), settings(), [] {}, {}, launch, {});
        check(bool(error) == (index == 8));
    }
    check(jobs.size() == 8 && routes.withdraw().size() == 8);
    for (auto &job : jobs)
        job();
    check(!routes.next());

    jobs.clear();
    auto fill = [](BrokerPipe &pipe, auto, auto) {
        for (int i = 0; i < 65; ++i)
            pipe.send(Json{{"type", "candidate"}, {"candidate", std::to_string(i)}}.dump());
    };
    check(!routes.incoming(incoming("live"), settings(), [] {}, {}, launch, fill));
    auto signal = [&](Json payload) {
        routes.receive({{"type", "signal"}, {"session_id", "live"}, {"signal", payload}});
    };
    signal({{"type", "hello"}, {"device_name", "test"}, {"device_key", "key"},
            {"protocol_major", arc::protocol_major}});
    std::string sdp = "a=fingerprint:sha-256 01";
    for (int i = 1; i < 32; ++i)
        sdp += ":AB";
    signal({{"type", "offer"}, {"sdp", sdp}, {"signature", "proof"}});
    jobs.at(0)();
    check(routes.next().has_value());
    auto first = routes.next()->second;
    std::stop_source withdrawal;
    routes.reconnect([] {}, withdrawal.get_token());
    check(routes.next()->second == first);
    for (int i = 0; i < 64; ++i) {
        auto item = routes.next().value();
        check(Json::parse(item.second).at("signal").at("candidate") == std::to_string(i));
        item.first->delivered();
    }
    // Emulate the last session finishing while the service's withdrawal
    // is in flight. The next write scan must not discard the final bye.
    withdrawal.request_stop();
    check(!routes.next());
    check(routes.withdraw() == std::vector<std::string>{"live"});
}
void deadlines() {
    BrokerSessions routes;
    std::vector<std::future<void>> tasks;
    auto launch = [&](auto job) { tasks.emplace_back(std::async(std::launch::async, std::move(job))); };
    auto start = arc::Clock::now();
    for (auto id : {"missing-hello", "missing-offer"})
        check(!routes.incoming(incoming(id), settings(), [] {}, {}, launch, {}));
    std::this_thread::sleep_for(1s);
    routes.receive({{"type", "signal"}, {"session_id", "missing-offer"},
                    {"signal", {{"type", "hello"}, {"device_key", "key"}, {"device_name", "peer"},
                                {"protocol_major", arc::protocol_major}}}});
    for (auto &task : tasks)
        task.get();
    check(arc::Clock::now() >= start + 21s);
    std::set<std::string> seen;
    while (auto packet = routes.next()) {
        auto msg = Json::parse(packet->second);
        check(msg.at("signal").at("type") == "bye" && msg.at("signal").at("reason") == "error");
        seen.insert(msg.at("session_id").get<std::string>());
        packet->first->delivered();
    }
    check(seen == std::set<std::string>{"missing-hello", "missing-offer"});
}
} // namespace
int main() try {
    limits();
    deadlines();
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << std::endl;
    return 1;
}
