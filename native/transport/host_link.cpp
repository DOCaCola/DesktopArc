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
    auto &sessions = service.sessions;
    auto wake = [weak = std::weak_ptr(link)] {
        if (auto active = weak.lock())
            active->wake();
    };
    sessions.reconnect(wake, stop);
    std::stop_source pending;
    struct Cancel {
        std::stop_source &source;
        ~Cancel() { source.request_stop(); }
    } cancel{pending};
    std::shared_ptr<BrokerPipe> sending;
    std::deque<std::string> rejections;
    std::deque<std::string> outgoing;
    outgoing.push_back(Json{{"type", "resume"},
                            {"session_ids", std::vector<std::string>(snapshot.session_ids().begin(),
                                                                    snapshot.session_ids().end())}}.dump());
    outgoing.push_back(presence(snapshot.presence()));
    link->dispatch([&]() -> std::optional<std::string> {
        if (outgoing.empty())
            if (auto change = roster->take())
                outgoing.push_back(presence(*change));
        if (!outgoing.empty())
            return outgoing.front();
        if (auto packet = sessions.next()) {
            sending = std::move(packet->first);
            return std::move(packet->second);
        }
        if (rejections.empty())
            return {};
        return rejections.front();
    }, [&] {
        if (sending)
            std::exchange(sending, {})->delivered();
        else if (!outgoing.empty())
            outgoing.pop_front();
        else
            rejections.pop_front();
    }, [&](Json message) {
        if (message.at("type") == "unknown_device") {
            service.report(rpc::BrokerEvent::UNKNOWN_DEVICE, {});
            return;
        }
        if (message.at("type") == "signal" || message.at("type") == "session_ended")
            return sessions.receive(message);
        if (message.at("type") != "incoming")
            return;
        using broker::Mode;
        auto host = target.mode() == rpc::BrokerOpen::DIRECT_ONLY ? Mode::Direct
                    : target.mode() == rpc::BrokerOpen::RELAY_ONLY ? Mode::Relay : Mode::Automatic;
        auto &mode = message.at("mode");
        auto client = mode == "direct_only" ? Mode::Direct : mode == "relay_only" ? Mode::Relay : Mode::Automatic;
        auto settings = broker::ice_settings(host, client, message.at("relays"), dial->selected_proxy(),
                                             target.port_mapping());
        auto reason = settings ? sessions.incoming(message, std::move(*settings), wake, pending.get_token(),
                                                   service.launch, service.run)
                               : std::optional<std::string>("The host and client require incompatible direct and relay modes.");
        if (reason && rejections.size() < 64 && message.at("session_id").get_ref<const std::string &>().size() <= 256)
            rejections.push_back(wire::broker_signal(message.at("session_id").get<std::string>(),
                               {{"type", "bye"}, {"reason", "error"}, {"message", *reason}}));
    }, [&] {
        std::vector<std::string> byes;
        for (auto &id : sessions.withdraw())
            byes.push_back(wire::broker_signal(id, {{"type", "bye"}, {"reason", "ended"},
                                                     {"message", "The host's account changed"}}));
        return byes;
    });
}
void host_link(const rpc::BrokerOpen &target, const Transport::BrokerChannel &service, std::stop_token stop) {
    try {
        run_link(target, service, stop);
    } catch (const Terminated &) {
        throw;
    } catch (const std::exception &) {
        if (!stop.stop_requested())
            service.report(broker::failure_kind(std::current_exception(), false), {});
    }
}
} // namespace arc::direct
