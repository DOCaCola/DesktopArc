// SPDX-License-Identifier: MPL-2.0
#include "hub.hpp"
#include <cmath>

namespace arc::broker {
using namespace std::chrono_literals;
namespace {
constexpr auto resume_window = 120s;
constexpr size_t max_held = 64;
Json ended(const std::string &id) {
    return {{"type", "session_ended"}, {"session_id", id}};
}
} // namespace
Hub::Side *Hub::Session::find(View id) {
    if (client.device == id)
        return &client;
    if (host.device == id)
        return &host;
    return nullptr;
}
void Hub::send(const std::string &id, Json msg) {
    if (auto it = connections.find(id); it != connections.end())
        outgoing.push_back({it->second.link, std::move(msg)});
}
void Hub::notify(int64_t owner, const Json &message) {
    for (auto &[id, peer] : connections)
        if (peer.record.owner == owner && peer.record.role == "client")
            send(id, message);
}
Json Hub::entry(const DeviceRecord &record) const {
    auto peer = connections.find(record.id);
    bool online = peer != connections.end();
    Json host = {{"device_id", record.id},
                 {"name", record.name},
                 {"platform", record.platform},
                 {"key", record.key},
                 {"online", online},
                 {"users", online ? Json(peer->second.users) : Json::array()},
                 {"user_count", online ? peer->second.user_count : 0u}};
    if (!online && record.last_seen)
        host["last_seen"] = uint64_t(*record.last_seen);
    return host;
}
void Hub::presence(const DeviceRecord &record) {
    notify(record.owner, {{"type", "host_changed"}, {"host", entry(record)}});
}
std::optional<Connection> Hub::authenticate(View nonce, const Json &auth, Timestamp now) {
    if (auth.at("type") != "authenticate")
        throw Rejection("expected authentication");
    auto key = identity::PublicKey::parse(auth.at("key").get<std::string>());
    if (!key.verify(identity::Proof::broker(broker.origin, decode_nonce(nonce)),
                    auth.at("signature").get<std::string>()))
        throw Rejection("invalid device proof");
    auto record = store.by_key(key.encode());
    if (!record)
        return {};
    record->name = auth.at("name").get<std::string>();
    record->platform = auth.at("platform").get<std::string>();
    auto account = store.account(record->owner);
    store.update(record->id, record->name, record->platform);
    auto &id = record->id;
    Connection link{id, ++generation};
    if (auto previous = connections.find(id); previous != connections.end())
        outgoing.push_back({previous->second.link, {}});
    connections.insert_or_assign(
        id, Online{link, *record, account, auth.at("protocol_major").get<uint32_t>(), {}, 0});
    send(id, {{"type", "welcome"},
              {"device_id", id},
              {"account", account.public_info()},
              {"relays", relays_for(relay, id, now.unix_seconds)}});
    if (record->role == "client") {
        auto hosts = Json::array();
        for (auto &device : store.devices(record->owner))
            if (device.role == "host")
                hosts.push_back(entry(device));
        send(id, {{"type", "hosts"}, {"hosts", std::move(hosts)}});
    } else
        presence(*record);
    return link;
}
void Hub::detach(const Connection &link, Timestamp now) {
    auto it = connections.find(link.id);
    if (it == connections.end() || it->second.link.generation != link.generation)
        return;
    auto record = it->second.record;
    connections.erase(it);
    for (auto &[id, session] : sessions)
        if (auto side = session.find(link.id); side && !side->disconnected)
            side->disconnected = now.monotonic;
    record.last_seen = now.unix_seconds;
    store.last_seen(link.id, now.unix_seconds);
    if (record.role == "host")
        presence(record);
}
unsigned Hub::limit(const std::string &key, size_t max, Time now) {
    auto &times = requests[key];
    while (!times.empty() && now - times.front() >= 60s)
        times.pop_front();
    if (times.size() >= max)
        return unsigned(std::chrono::ceil<std::chrono::seconds>(60s - (now - times.front())).count());
    times.push_back(now);
    return 0;
}
void Hub::connect(const Online &peer, const Json &message, Timestamp now) {
    if (peer.record.role != "client")
        return;
    auto &client = peer.record;
    auto request = message.at("request_id").get<uint32_t>();
    auto fail = [&](wire::ConnectFailure reason, std::optional<uint32_t> retry = {},
                    std::optional<wire::DeviceRole> update = {}) {
        send(client.id, Json::parse(wire::connection_failed(request, reason, retry, update)));
    };
    auto device_wait = limit("device/" + client.id, 10, now.monotonic);
    auto account_wait = limit("account/" + std::to_string(client.owner), 30, now.monotonic);
    if (auto wait = std::max(device_wait, account_wait))
        return fail(wire::ConnectFailure::RateLimited, wait);
    auto host = store.device(message.at("host").get<std::string>());
    if (!host || host->role != "host" || host->owner != client.owner)
        return fail(wire::ConnectFailure::UnknownHost);
    auto online = connections.find(host->id);
    if (online == connections.end())
        return fail(wire::ConnectFailure::Offline);
    if (online->second.version != peer.version)
        return fail(wire::ConnectFailure::Version, {},
                    peer.version < online->second.version ? wire::DeviceRole::Client
                                                          : wire::DeviceRole::Host);
    auto id = random_id();
    Json info = {{"device_id", client.id},
                 {"key", client.key},
                 {"name", client.name},
                 {"account_name", peer.account.name}};
    send(host->id, {{"type", "incoming"},
                    {"session_id", id},
                    {"client", std::move(info)},
                    {"mode", message.at("mode")},
                    {"relays", relays_for(relay, host->id, now.unix_seconds)}});
    send(client.id, {{"type", "session"},
                     {"session_id", id},
                     {"request_id", request},
                     {"host", host->id},
                     {"relays", relays_for(relay, client.id, now.unix_seconds)}});
    sessions.emplace(id, Session{{client.id, {}, {}, 0}, {host->id, {}, {}, 0}});
}
void Hub::end(const std::string &id) {
    auto session = sessions.extract(id);
    for (auto side : {&session.mapped().client, &session.mapped().host})
        if (!side->disconnected)
            send(side->device, ended(id));
}
void Hub::signal(const Online &peer, const Json &message, Time now) {
    auto id = message.at("session_id").get<std::string>();
    auto it = sessions.find(id);
    if (it == sessions.end())
        return send(peer.record.id, ended(id));
    auto &session = it->second;
    auto side = session.find(peer.record.id);
    if (!side || side->disconnected || session.closing)
        return send(peer.record.id, ended(id));
    auto &other = side == &session.client ? session.host : session.client;
    auto &signal = message.at("signal");
    auto bye = signal.contains("type") && signal.at("type") == "bye";
    Json forwarded = {{"type", "signal"}, {"session_id", id}, {"signal", signal}};
    if (!other.disconnected) {
        send(other.device, std::move(forwarded));
        if (bye)
            sessions.erase(it);
        return;
    }
    auto size = forwarded.dump().size();
    if (now - *other.disconnected >= resume_window || other.held.size() >= max_held ||
        size > max_frame - other.bytes)
        return end(id);
    other.bytes += size;
    other.held.push_back(std::move(forwarded));
    session.closing = bye;
}
void Hub::resume(const Online &peer, const Json &message, Time now) {
    auto &from = peer.record.id;
    for (auto &item : message.at("session_ids")) {
        auto id = item.get<std::string>();
        auto it = sessions.find(id);
        auto side = it == sessions.end() ? nullptr : it->second.find(from);
        if (!side) {
            send(from, ended(id));
            continue;
        }
        if (side->disconnected && now - *side->disconnected >= resume_window) {
            end(id);
            send(from, ended(id));
            continue;
        }
        side->disconnected.reset();
        for (auto &msg : side->held)
            send(from, std::move(msg));
        side->held.clear();
        side->bytes = 0;
        if (it->second.closing)
            sessions.erase(it);
    }
}
void Hub::forget(const DeviceRecord &record) {
    auto connection = connections.extract(record.id);
    if (!connection.empty())
        outgoing.push_back({connection.mapped().link, {}});
    std::vector<std::string> stale;
    for (auto &[id, s] : sessions)
        if (s.find(record.id))
            stale.push_back(id);
    for (auto &id : stale)
        end(id);
    if (record.role == "host")
        notify(record.owner, {{"type", "host_removed"}, {"device_id", record.id}});
}
void Hub::handle(const Connection &link, const Json &message, Timestamp now) {
    auto it = connections.find(link.id);
    if (it == connections.end() || it->second.link.generation != link.generation)
        return;
    auto &peer = it->second;
    auto &tag = message.at("type");
    if (tag == "connect")
        connect(peer, message, now);
    else if (tag == "signal")
        signal(peer, message, now.monotonic);
    else if (tag == "resume")
        resume(peer, message, now.monotonic);
    else if (tag == "presence" && peer.record.role == "host") {
        peer.users = message.at("users").get<std::vector<std::string>>();
        peer.user_count = message.at("user_count").get<uint32_t>();
        presence(peer.record);
    } else if (tag == "leave") {
        if (auto record = store.remove(link.id, false))
            forget(*record);
    }
}
void Hub::sweep(Timestamp now) {
    for (auto &record : store.removals())
        forget(record);
    std::vector<std::string> stale;
    auto expired = [&](const Side &side) {
        return side.disconnected && now.monotonic - *side.disconnected >= resume_window;
    };
    for (auto &[id, s] : sessions)
        if (expired(s.client) || expired(s.host))
            stale.push_back(id);
    for (auto &id : stale)
        end(id);
    std::erase_if(requests, [&](auto &item) { return now.monotonic - item.second.back() >= 60s; });
}
} // namespace arc::broker
