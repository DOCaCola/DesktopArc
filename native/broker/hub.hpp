// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "store.hpp"
#include <chrono>
#include <deque>
#include <map>

namespace arc::broker {
struct Timestamp {
    std::chrono::steady_clock::time_point monotonic;
    int64_t unix_seconds;
};
struct Connection {
    std::string id;
    uint64_t generation;
};
struct Delivery {
    Connection target;
    std::optional<Json> message;
};
using Outbox = std::vector<Delivery>;
class Hub {
    using Time = std::chrono::steady_clock::time_point;
    struct Online {
        Connection link;
        DeviceRecord record;
        Account account;
        uint32_t version;
        std::vector<std::string> users;
        uint32_t user_count = 0;
    };
    struct Side {
        std::string device;
        std::optional<Time> disconnected;
        std::deque<Json> held;
        size_t bytes = 0;
    };
    struct Session {
        Side client, host;
        bool closing = false;
        Side *find(View id);
    };
    Address broker;
    Store &store;
    std::optional<RelayConfig> relay;
    uint64_t generation = 0;
    std::map<std::string, Online> connections;
    std::map<std::string, Session> sessions;
    std::map<std::string, std::deque<Time>> requests;
    Outbox outgoing;
    void send(const std::string &, Json);
    void notify(int64_t owner, const Json &);
    Json entry(const DeviceRecord &) const;
    void presence(const DeviceRecord &);
    unsigned limit(const std::string &key, size_t max, Time now);
    void connect(const Online &, const Json &, Timestamp);
    void signal(const Online &, const Json &, Time);
    void resume(const Online &, const Json &, Time);
    void forget(const DeviceRecord &);
    void end(const std::string &);

  public:
    Hub(Address broker, Store &store, std::optional<RelayConfig> relay = {})
        : broker(std::move(broker)), store(store), relay(std::move(relay)) {}
    std::optional<Connection> authenticate(View nonce, const Json &auth, Timestamp);
    void detach(const Connection &, Timestamp);
    void handle(const Connection &, const Json &, Timestamp);
    void sweep(Timestamp);
    Outbox take() { return std::exchange(outgoing, {}); }
};
} // namespace arc::broker
