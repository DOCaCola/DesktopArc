// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "protocol.hpp"
#include "worker.pb.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <stop_token>

namespace arc::direct {
// One signaling queue per session. A link owns neither the RTC connection
// nor queued writes. A successful WebSocket write commits just its front.
class BrokerPipe : public std::enable_shared_from_this<BrokerPipe> {
    friend class BrokerSessions;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::deque<std::string> input, output;
    size_t input_bytes = 0, output_bytes = 0;
    bool aborted = false, done = false;
    std::function<void()> wake_link, wake_session;
    void push(std::string text);
    void abort();
  public:
    const std::string id;
    const broker::Settings settings;
    std::atomic<bool> waiting{true};
    BrokerPipe(std::string id, broker::Settings settings)
        : id(std::move(id)), settings(std::move(settings)) {}
    void send(std::string_view text);
    std::optional<std::string> poll(Clock::time_point, std::stop_token, const std::function<void()> &progress = {});
    void subscribe(std::function<void()> notify);
    void depart(std::string_view bye);
    void delivered();
    void finish();
};

class BrokerSessions {
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<BrokerPipe>> sessions;
    std::stop_token withdrawn;
    void reap();
  public:
    using Run = std::function<void(BrokerPipe &, desktoparc::worker::v1::BrokerAdmit, std::string)>;
    using Launch = std::function<void(std::function<void()>)>;
    using Packet = std::pair<std::shared_ptr<BrokerPipe>, std::string>;
    void reconnect(std::function<void()> wake, std::stop_token);
    std::vector<std::string> withdraw();
    std::optional<Packet> next();
    void receive(const wire::Json &message);
    std::optional<std::string> incoming(const wire::Json &, broker::Settings, std::function<void()> wake,
                                        std::stop_token, const Launch &, Run);
};
} // namespace arc::direct
