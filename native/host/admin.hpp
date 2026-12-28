// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "config.hpp"
#include "broker_state.hpp"
#include "protocol.hpp"
#include "worker_channel.hpp"
#include <mutex>
#include <stop_token>
#include <thread>

namespace arc::host::admin {
inline constexpr wchar_t pipe_name[] = LR"(\\.\pipe\DesktopArcHostAdmin)";
using broker::Json;
using Reply = std::function<void(const Json &)>;
using Launch = std::function<std::shared_ptr<arc::ipc::WorkerChannel>()>;
using Changed = std::function<void(const HostConfig &)>;

class Account {
    std::filesystem::path directory;
    broker::Profile profile;
    Launch launch;
    Changed changed;
    std::function<BrokerStatus()> status;
    std::mutex mutex;
    std::optional<std::stop_source> approval;

  public:
    Account(std::filesystem::path, const identity::Device &, std::string name, Launch, Changed,
            std::function<BrokerStatus()>);
    Json handle(const Json &, std::stop_token, const Reply &);
};

// Two local connections allow status or leave while approval is pending.
class Server {
    std::vector<std::jthread> listeners;
  public:
    explicit Server(Account &, const std::wstring &name = pipe_name);
};

Json request(const std::wstring &pipe, uint32_t service_pid, const Json &, const Reply &);
int command(int argc, char **argv);
} // namespace arc::host::admin
