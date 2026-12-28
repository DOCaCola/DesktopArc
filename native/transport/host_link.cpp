// SPDX-License-Identifier: MPL-2.0
#include "host_link.hpp"
#include "host_dial.hpp"
#include "broker_failure.hpp"
#include <deque>
#include <mutex>

namespace arc::direct {
namespace {
namespace rpc = desktoparc::worker::v1;
using wire::Json;

// Only the IPC reader publishes changes. Keep just the latest roster and
// wake the WebSocket thread once, without waiting for any network I/O.
struct Roster {
    std::mutex mutex;
    std::optional<rpc::BrokerPresence> latest;
    std::weak_ptr<broker::Link> link;
    void update(rpc::BrokerPresence value) {
        bool wake;
        {
            std::lock_guard lock(mutex);
            wake = !latest;
            latest = std::move(value);
        }
        if (wake)
            if (auto active = link.lock())
                active->wake();
    }
    std::optional<rpc::BrokerPresence> take() {
        std::lock_guard lock(mutex);
        return std::exchange(latest, {});
    }
};

std::string presence(const rpc::BrokerPresence &value) {
    return Json{{"type", "presence"}, {"user_count", value.count()},
                {"users", std::vector<std::string>(value.users().begin(), value.users().end())}}.dump();
}
} // namespace

static void run_link(const rpc::BrokerOpen &target, const Transport::BrokerChannel &service, std::stop_token stop) {
    auto address = broker::Address::parse(target.url());
    std::optional<broker::HostDial> dial;
    try {
        dial.emplace(address, target.proxy_url(), stop);
    } catch (const std::exception &) {
        if (!stop.stop_requested())
            service.report(broker::failure_kind(std::current_exception(), true), {});
        return;
    }
    std::shared_ptr<broker::Link> link;
    try {
        link = dial->open(service.authenticate);
    } catch (const broker::Refused &) {
        // Link authenticates on the WebSocket. The only refusal during
        // this exchange is an explicit unknown_device after the proof.
        service.report(rpc::BrokerEvent::UNKNOWN_DEVICE, {});
        return;
    }
    auto roster = std::make_shared<Roster>();
    roster->link = link;
    service.subscribe([roster](rpc::BrokerPresence value) { roster->update(std::move(value)); });
    auto snapshot = service.report(rpc::BrokerEvent::WELCOME, link->registration().at("device_id").get<std::string>());
    std::deque<std::string> outgoing;
    outgoing.push_back(Json{{"type", "resume"},
                            {"session_ids", std::vector<std::string>(snapshot.session_ids().begin(),
                                                                    snapshot.session_ids().end())}}.dump());
    outgoing.push_back(presence(snapshot.presence()));
    link->dispatch([&]() -> std::optional<std::string> {
        if (outgoing.empty())
            if (auto change = roster->take())
                outgoing.push_back(presence(*change));
        if (outgoing.empty())
            return {};
        return outgoing.front();
    }, [&] { outgoing.pop_front(); }, [&](Json message) {
        if (message.at("type") == "unknown_device") {
            service.report(rpc::BrokerEvent::UNKNOWN_DEVICE, {});
            return;
        }
        if (message.at("type") != "incoming")
            return;
        const auto &mode = message.at("mode");
        bool incompatible = (target.mode() == rpc::BrokerOpen::DIRECT_ONLY && mode == "relay_only") ||
                            (target.mode() == rpc::BrokerOpen::RELAY_ONLY && mode == "direct_only");
        if (outgoing.size() >= 64)
            throw std::runtime_error("broker signal queue full");
        auto reason = incompatible ? "The host and client require incompatible direct and relay modes."
                                   : "The host cannot accept brokered sessions yet.";
        outgoing.push_back(wire::broker_signal(message.at("session_id").get<std::string>(),
                            {{"type", "bye"}, {"reason", "error"}, {"message", reason}}));
    });
}
void host_link(const rpc::BrokerOpen &target, const Transport::BrokerChannel &service, std::stop_token stop) {
    try {
        run_link(target, service, stop);
    } catch (const std::exception &) {
        if (!stop.stop_requested())
            service.report(broker::failure_kind(std::current_exception(), false), {});
    }
}
} // namespace arc::direct
