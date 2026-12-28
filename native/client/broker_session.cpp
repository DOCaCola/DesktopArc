// SPDX-License-Identifier: MPL-2.0
#include "broker_session.hpp"
#include "session_end.hpp"
#include "broker_ice.hpp"
#include <boost/asio/write.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <algorithm>
#include <utility>

namespace arc::client {
using broker::Json;
using broker::Mode;
using identity::PublicKey;
namespace {
const char *wire_mode(Mode mode) {
    switch (mode) {
    case Mode::Automatic:
        return "automatic";
    case Mode::Direct:
        return "direct_only";
    case Mode::Relay:
        return "relay_only";
    }
    throw std::invalid_argument("invalid broker connection mode");
}
AccountHost parse_host(const Json &host) {
    const auto &id = host.at("device_id").get_ref<const std::string &>();
    if (id.empty() || id.find('\0') != std::string::npos)
        throw std::invalid_argument("invalid broker host ID");
    std::optional<uint64_t> seen;
    if (host.contains("last_seen") && !host.at("last_seen").is_null())
        seen = host.at("last_seen").get<uint64_t>();
    return {id,
            host.at("name"),
            host.at("platform"),
            PublicKey::parse(host.at("key").get<std::string>()),
            host.at("online").get<bool>(),
            seen,
            host.at("users").get<std::vector<std::string>>(),
            host.at("user_count").get<uint32_t>()};
}
using namespace std::chrono_literals;
} // namespace
broker::Profile client_profile(const identity::Device &key, const std::string &name) {
#ifdef __APPLE__
    constexpr auto platform = "macos";
#else
    constexpr auto platform = "linux";
#endif
    return {key, wire::DeviceRole::Client, name, platform};
}

void open_tunnel(boost::asio::ip::tcp::socket &socket, const broker::Address &address,
                 const rtc::ProxyServer &proxy) {
    namespace http = boost::beast::http;
    auto request = proxy_request(address.host, address.port, proxy);
    boost::asio::write(socket, boost::asio::buffer(request));
    boost::beast::flat_buffer data;
    http::response_parser<http::empty_body> response;
    response.skip(true);
    http::read_header(socket, data, response);
    if (response.get().result_int() != 200 || data.size())
        throw std::runtime_error("broker proxy refused CONNECT");
}

struct BrokerChannel {
    const std::string host;
    const PublicKey peer;
    const BrokerRoute route;
    std::string id;
    Json relays;
    std::deque<std::string> inbox;
    size_t bytes = 0;
    std::exception_ptr error;
    BrokerChannel(const AccountHost &entry, BrokerRoute route)
        : host(entry.id), peer(entry.key), route(std::move(route)) {}
};

BrokerSession::BrokerSession(BrokerAccount &account, std::shared_ptr<BrokerChannel> channel)
    : account(account), channel(std::move(channel)) {
}
BrokerSession::~BrokerSession() {
    // Opening the session can fail before the signaling reader starts,
    // for example if the broker has no relay for a relay-only request.
    if (channel)
        finish("error", true);
}
void BrokerSession::finish(std::string_view reason, bool wait) noexcept {
    account.close(std::exchange(channel, {}), reason, wait);
}
const PublicKey &BrokerSession::host_key() const {
    return channel->peer;
}
ice::Options BrokerSession::options() const {
    auto &route = channel->route;
    auto settings = broker::ice_settings(Mode::Automatic, route.mode, channel->relays, route.proxy, false);
    return broker::ice_options(settings.value(), ice::ephemeral, route.bind);
}
void BrokerSession::send(std::string_view text) {
    auto packet = wire::broker_signal(channel->id, wire::parse(wire::Link::Direct, text));
    std::lock_guard lock(account.mutex);
    if (channel->error)
        std::rethrow_exception(channel->error);
    if (account.terminal)
        std::rethrow_exception(account.terminal);
    if (account.leaving)
        throw std::runtime_error("account signing out");
    account.enqueue(std::move(packet));
}
std::optional<std::string> BrokerSession::receive(std::stop_token stop) {
    std::unique_lock lock(account.mutex);
    account.changed.wait(lock, stop,
                         [&] { return account.terminal || channel->error || !channel->inbox.empty(); });
    if (stop.stop_requested())
        return {};
    if (account.terminal)
        std::rethrow_exception(account.terminal);
    if (channel->error)
        std::rethrow_exception(channel->error);
    auto text = std::move(channel->inbox.front());
    channel->inbox.pop_front();
    channel->bytes -= text.size();
    return text;
}

BrokerAccount::BrokerAccount(broker::Profile client, BrokerRoute settings, AccountEvents *events)
    : profile(std::move(client)), route(std::move(settings)), events(events),
      worker([this](std::stop_token stop) { run(stop); }) {
}

BrokerAccount::~BrokerAccount() {
    worker.request_stop();
    {
        std::lock_guard lock(mutex);
        attempt.request_stop();
    }
    worker.join();
}

void BrokerAccount::set_network(Mode mode, std::optional<std::string> proxy) {
    std::lock_guard lock(mutex);
    route.mode = mode;
    if (route.proxy != proxy) {
        route.proxy = std::move(proxy);
        attempt.request_stop();
        changed.notify_all();
    }
}
void BrokerAccount::sign_out() {
    std::lock_guard lock(mutex);
    if (terminal || leaving)
        return;
    enqueue(R"({"type":"leave"})");
    leaving = true;
    changed.notify_all();
}

void BrokerAccount::run(std::stop_token stop) {
    auto delay = 1s;
    if (events)
        events->connecting();
    while (!stop.stop_requested()) {
        auto settings = [&] {
            std::lock_guard lock(mutex);
            attempt = std::stop_source{};
            return route;
        }();
        std::stop_callback cancel(stop, [this] { attempt.request_stop(); });
        bool removed = false;
        bool transient = false;
        std::exception_ptr problem;
        try {
            visit_link(
                settings, profile, attempt.get_token(),
                [this](const Json &welcome) { return resume(welcome); },
                [&](broker::Link &connection, Json hosts) {
                    delay = 1s;
                    serve(connection, std::move(hosts));
                });
        } catch (const broker::Refused &error) {
            removed = error.status == 403;
            problem = std::current_exception();
        } catch (const boost::system::system_error &) {
            transient = true;
            problem = std::current_exception();
        } catch (const BrokerSessionLost &) {
            transient = true;
            problem = std::current_exception();
        } catch (...) {
            problem = std::current_exception();
        }
        std::unique_lock lock(mutex);
        if (stop.stop_requested())
            return;
        if (attempt.stop_requested() && !terminal) {
            delay = 1s;
            lock.unlock();
            if (events)
                events->connecting();
            continue;
        }
        if (terminal)
            problem = terminal;
        if (!events || !transient || terminal) {
            terminal = problem;
            changed.notify_all();
            lock.unlock();
            if (events) {
                if (removed) {
                    events->removed();
                    return;
                }
                try {
                    std::rethrow_exception(problem);
                } catch (const std::exception &error) {
                    events->failed(error.what());
                } catch (...) {
                    events->failed("broker connection failed");
                }
            }
            return;
        }
        lock.unlock();
        events->connecting();
        lock.lock();
        changed.wait_for(lock, stop, delay, [&] { return attempt.stop_requested(); });
        delay = attempt.stop_requested() ? 1s : std::min(delay * 2, 60s);
    }
}

Json BrokerAccount::resume(const Json &welcome) {
    auto &observed = welcome.at("device_id").get_ref<const std::string &>();
    if (observed.empty() || observed.find('\0') != std::string::npos)
        throw std::invalid_argument("invalid broker client ID");
    if (!device_id.empty() && observed != device_id)
        throw broker::Refused(403, "broker device registration changed");
    device_id = observed;
    std::lock_guard lock(mutex);
    auto ids = Json::array();
    for (auto &[id, session] : sessions)
        ids.push_back(id);
    for (auto &packet : outgoing)
        if (!packet.closing.empty())
            ids.push_back(packet.closing);
    return {{"type", "resume"}, {"session_ids", std::move(ids)}};
}
void BrokerAccount::serve(broker::Link &connection, Json hosts) {
    const auto &welcome = connection.registration();
    const auto &info = welcome.at("account");
    if (events)
        events->connected({welcome.at("device_id"), info.at("email"), info.at("display_name")});
    update(std::move(hosts));
    {
        std::lock_guard lock(mutex);
        if (leaving && outgoing.empty())
            enqueue(R"({"type":"leave"})");
        link = &connection;
        changed.notify_all();
    }
    try {
        connection.dispatch([this] { return next(); }, [this] { delivered(); },
                            [this](Json message) { receive(std::move(message)); });
    } catch (...) {
        std::lock_guard lock(mutex);
        link = nullptr;
        changed.notify_all();
        throw;
    }
}

void BrokerAccount::enqueue(std::string text, std::string closing, uint32_t request) {
    if (outgoing.size() >= 256 || text.size() > max_frame - queued)
        throw std::length_error("broker signal queue full");
    outgoing.push_back({std::move(text), std::move(closing), request});
    queued += outgoing.back().text.size();
    if (link)
        link->wake();
}
std::optional<std::string> BrokerAccount::next() {
    std::lock_guard lock(mutex);
    while (!outgoing.empty()) {
        auto &item = outgoing.front();
        if (!item.request || pending.contains(item.request))
            return item.text;
        // A cancelled request that never reached the WebSocket.
        queued -= item.text.size();
        outgoing.pop_front();
    }
    return {};
}
void BrokerAccount::delivered() {
    std::lock_guard lock(mutex);
    auto &item = outgoing.front();
    queued -= item.text.size();
    outgoing.pop_front();
    changed.notify_all();
}
void BrokerAccount::end(const std::string &id, std::string_view reason) {
    enqueue(wire::broker_signal(id, {{"type", "bye"}, {"reason", reason}, {"message", ""}}), id);
}
void BrokerAccount::retire(const Channel &channel, std::exception_ptr error) {
    channel->error = std::move(error);
    changed.notify_all();
}
void BrokerAccount::close(const Channel &channel, std::string_view reason, bool wait) noexcept {
    std::unique_lock lock(mutex);
    if (!sessions.erase(channel->id) || terminal || leaving)
        return;
    try {
        end(channel->id, reason);
        if (!wait)
            return;
        // This session may be the account's last owner. Allow its Bye
        // to leave the socket without waiting for sibling streams to drain.
        changed.wait_for(lock, 300ms, [&] {
            return !link || std::ranges::none_of(
                                outgoing, [&](const Packet &item) { return item.closing == channel->id; });
        });
    } catch (...) {
        terminal = std::current_exception();
        changed.notify_all();
        attempt.request_stop();
    }
}
const AccountHost &BrokerAccount::find(std::string_view target) const {
    if (auto it = directory.find(std::string(target)); it != directory.end())
        return it->second;
    const AccountHost *selected = nullptr;
    if (route.lookup == HostLookup::DeviceIDOrName) {
        for (auto &[id, host] : directory) {
            if (host.name != target)
                continue;
            if (selected)
                throw std::runtime_error("ambiguous host name, specify a device ID");
            selected = &host;
        }
    }
    if (!selected)
        throw std::runtime_error("no matching host on this account");
    return *selected;
}
BrokerSession BrokerAccount::open(std::string_view host, std::optional<identity::Fingerprint> pin,
                                  std::optional<std::string> bind, Clock::time_point deadline,
                                  std::stop_token stop, bool resuming) {
    std::unique_lock lock(mutex);
    auto wait = [&](auto ready) {
        auto awake = changed.wait_until(lock, stop, deadline, [&] { return terminal || leaving || ready(); });
        if (terminal)
            std::rethrow_exception(terminal);
        if (leaving || stop.stop_requested())
            throw std::runtime_error("session stopped");
        if (!awake)
            throw BrokerSessionLost("broker connection timeout");
    };
    wait([&] {
        if (!link || attempt.stop_requested())
            return false;
        // A broker restart can reconnect the client before the host.
        // A first connection still reports an offline host immediately.
        const auto &host_entry = find(host);
        if (pin && host_entry.key.fingerprint() != *pin)
            throw direct::ChangedKey(host_entry.key.fingerprint());
        return !resuming || host_entry.online;
    });
    const auto &entry = find(host);
    if (!entry.online)
        throw SessionEnded(ARC_HOST_UNREACHABLE, "broker host is offline");
    auto settings = route;
    if (bind)
        settings.bind = std::move(bind);
    auto channel = std::make_shared<BrokerChannel>(entry, std::move(settings));
    do {
        ++next_request;
    } while (!next_request || pending.contains(next_request));
    auto request = next_request;
    Json message = {
        {"type", "connect"}, {"request_id", request}, {"host", entry.id}, {"mode", wire_mode(route.mode)}};
    pending.emplace(request, channel);
    try {
        enqueue(message.dump(), {}, request);
        wait([&] { return !channel->id.empty() || channel->error; });
        if (channel->error)
            std::rethrow_exception(channel->error);
        return BrokerSession(*this, channel);
    } catch (...) {
        pending.erase(request);
        lock.unlock();
        if (!channel->id.empty())
            close(channel, stop.stop_requested() ? "ended" : "error", false);
        throw;
    }
}

void BrokerAccount::update(Json message) {
    std::unique_lock lock(mutex);
    auto &type = message.at("type");
    if (type == "hosts") {
        std::map<std::string, AccountHost> replacement;
        for (auto &row : message.at("hosts")) {
            auto host = parse_host(row);
            if (!replacement.emplace(host.id, std::move(host)).second)
                throw std::invalid_argument("duplicate broker device ID");
        }
        directory.swap(replacement);
    } else if (type == "host_changed") {
        auto host = parse_host(message.at("host"));
        directory.insert_or_assign(host.id, std::move(host));
    } else {
        directory.erase(message.at("device_id").get<std::string>());
    }
    changed.notify_all();
    auto verify = [&](const Channel &channel) {
        auto entry = directory.find(channel->host);
        if (entry == directory.end())
            retire(channel, std::make_exception_ptr(std::runtime_error("broker host removed")));
        else if (auto key = entry->second.key.fingerprint(); key != channel->peer.fingerprint())
            retire(channel, std::make_exception_ptr(direct::ChangedKey(key)));
        return bool(channel->error);
    };
    std::erase_if(pending, [&](auto &item) { return verify(item.second); });
    std::erase_if(sessions, [&](auto &item) {
        if (!verify(item.second))
            return false;
        end(item.first, "error");
        return true;
    });
    if (events) {
        std::vector<AccountHost> snapshot;
        snapshot.reserve(directory.size());
        for (auto &[id, host] : directory)
            snapshot.push_back(host);
        lock.unlock();
        events->hosts(snapshot);
    }
}
void BrokerAccount::receive(Json message) {
    auto &type = message.at("type");
    if (type == "host_removed" || type == "host_changed" || type == "hosts")
        return update(std::move(message));
    std::lock_guard lock(mutex);
    if (type == "connect_failed" || type == "session") {
        auto request = message.at("request_id").get<uint32_t>();
        auto it = pending.find(request);
        if (type == "connect_failed") {
            if (it != pending.end()) {
                auto failure = "broker connection failed - " + message.at("reason").get<std::string>();
                auto &reason = message.at("reason");
                auto end = reason == "offline" || reason == "unknown_host" ? ARC_HOST_UNREACHABLE
                                                                           : ARC_SESSION_FAILED;
                if (reason == "version") {
                    const auto &side = message.at("update_side").get_ref<const std::string &>();
                    end = side == "client" ? ARC_CLIENT_OUTDATED : ARC_HOST_OUTDATED;
                    failure = "protocol versions differ (update the " + side + ")";
                }
                retire(it->second, std::make_exception_ptr(SessionEnded(end, failure)));
                pending.erase(it);
            }
            return;
        }
        auto id = message.at("session_id").get<std::string>();
        if (id.empty() || sessions.contains(id))
            throw std::invalid_argument("invalid broker session ID");
        if (it == pending.end()) {
            // The caller cancelled while the request was in flight.
            end(id, "ended");
            return;
        }
        auto channel = it->second;
        if (message.at("host") != channel->host)
            throw std::invalid_argument("incorrect broker session target");
        channel->id = id;
        channel->relays = std::move(message.at("relays"));
        // Install routing before waking the caller. Candidates can follow
        // the session response without waiting for the local RTC setup.
        sessions.emplace(id, channel);
        pending.erase(it);
        changed.notify_all();
        return;
    }
    if (type != "signal" && type != "session_ended")
        throw std::invalid_argument("unexpected broker event");
    auto id = message.at("session_id").get<std::string>();
    auto it = sessions.find(id);
    if (it == sessions.end())
        return;
    auto channel = it->second;
    if (type == "session_ended") {
        retire(channel, std::make_exception_ptr(BrokerSessionLost("broker session ended")));
        sessions.erase(it);
        return;
    }
    auto &signal = message.at("signal");
    auto text = signal.dump();
    if (channel->inbox.size() >= 256 || text.size() > max_frame - channel->bytes) {
        retire(channel, std::make_exception_ptr(std::length_error("broker session inbox full")));
        sessions.erase(it);
        end(id, "error");
        return;
    }
    channel->bytes += text.size();
    channel->inbox.push_back(std::move(text));
    if (signal.contains("type") && signal.at("type") == "bye")
        sessions.erase(it);
    changed.notify_all();
}
} // namespace arc::client
