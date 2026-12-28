// SPDX-License-Identifier: MPL-2.0
#include "hub.hpp"
#include <source_location>
using namespace arc::broker;
using namespace std::chrono_literals;
using arc::wire::DeviceRole;
void check(bool valid, std::source_location where = std::source_location::current()) {
    if (!valid)
        throw std::runtime_error("hub test at line " + std::to_string(where.line()));
}
int main() {
    auto broker = Address::parse("https://broker.test");
    Store store(":memory:");
    auto account = store.add_account("demo@example.test", "Demo", "test", 1).value();
    auto other = store.add_account("other@example.test", "Other", "test", 1).value();
    Hub hub(broker, store);
    Profile host{arc::identity::Device::generate(), DeviceRole::Host, "Host", "Windows"};
    Profile client{arc::identity::Device::generate(), DeviceRole::Client, "Client", "Mac"};
    Profile outsider{arc::identity::Device::generate(), DeviceRole::Client, "Other", "Mac"};
    Timestamp now{std::chrono::steady_clock::now(), 10};
    auto attach = [&](auto &profile, uint32_t version = arc::protocol_major) {
        auto nonce = challenge();
        auto auth = profile.authenticate(broker, {{"type", "challenge"}, {"nonce", nonce}});
        auth["protocol_major"] = version;
        return hub.authenticate(nonce, auth, now);
    };
    check(!attach(host));
    for (auto profile : {&host, &client, &outsider}) {
        auto token = store.token(profile == &outsider ? other.id : account.id, 100);
        store.enroll(broker, profile->enroll(broker, token), 2);
    }
    auto take = [&] {
        auto messages = hub.take();
        for (auto &delivery : messages)
            if (delivery.message)
                arc::wire::parse(arc::wire::Link::FromBroker, delivery.message->dump());
        return messages;
    };
    auto h = attach(host).value(), c = attach(client).value(), x = attach(outsider).value();
    auto hello = take();
    check(hello.size() == 5 && hello.at(2).message->at("hosts").size() == 1 &&
          hello.at(4).message->at("hosts").empty());
    Json msg = {{"type", "connect"}, {"host", h.id}, {"mode", "automatic"}, {"request_id", 1u}};
    hub.handle(x, msg, now);
    check(take().at(0).message->at("reason") == "unknown_host");
    auto old = h;
    h = attach(host, arc::protocol_major + 1).value();
    check(!take().at(0).message);
    hub.detach(old, now);
    hub.handle(old, {{"type", "leave"}}, now);
    hub.handle(c, msg, now);
    check(take().at(0).message->at("update_side") == "client");
    h = attach(host).value();
    take();
    hub.handle(c, msg, now);
    auto connected = take();
    auto id = connected.at(0).message->at("session_id");
    check(connected.size() == 2 && connected.at(1).target.id == c.id);
    Json signal = {
        {"type", "signal"}, {"session_id", id}, {"signal", {{"type", "candidate"}, {"candidate", nullptr}}}};
    hub.handle(x, signal, now);
    check(take().at(0).message->at("type") == "session_ended");
    hub.detach(h, now);
    check(!take().at(0).message->at("host").at("online").get<bool>());
    hub.handle(c, signal, now);
    check(take().empty());
    h = attach(host).value();
    take();
    hub.handle(h, {{"type", "resume"}, {"session_ids", Json::array({id})}}, now);
    check(take().at(0).message == signal);
    hub.detach(h, now);
    take();
    for (unsigned n = 0; n < 65; ++n)
        hub.handle(c, signal, now);
    check(take().at(0).message->at("type") == "session_ended");
    for (unsigned n = 3; n <= 11; ++n) {
        hub.handle(c, msg, now);
        auto result = take().at(0).message.value();
        check(result.at("reason") == (n <= 10 ? "offline" : "rate_limited"));
        if (n == 11)
            check(result.at("retry_after") == 60);
    }
    now.monotonic += 60s;
    h = attach(host).value();
    take();
    hub.handle(c, msg, now);
    check(take().size() == 2);
    hub.detach(h, now);
    take();
    now.monotonic += 120s;
    hub.sweep(now);
    check(take().at(0).message->at("type") == "session_ended");
    store.remove(h.id, true);
    hub.sweep(now);
    check(take().at(0).message->at("type") == "host_removed");
}
