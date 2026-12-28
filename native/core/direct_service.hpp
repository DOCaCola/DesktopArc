// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "worker_bridge.hpp"
#include <boost/asio/ip/tcp.hpp>

namespace arc::host {
// One run per transport generation. The owner loop serializes TLS completion,
// the privileged dispatcher and all outbound IPC. Only the IPC reader blocks.
class DirectService {
    struct State;
    std::shared_ptr<State> state;

  public:
    using Endpoint = boost::asio::ip::tcp::endpoint;
    struct Limits {
        size_t pending = 32;
        size_t connections = 64;
        std::chrono::milliseconds stage = std::chrono::seconds(10);
        std::chrono::milliseconds display_restore = std::chrono::seconds(10);
    };
    DirectService(WorkerBridge &, const identity::Device &, std::string host, Endpoint, pb::Hello,
                  std::function<Context()>, Limits);
    ~DirectService();
    DirectService(const DirectService &) = delete;
    DirectService &operator=(const DirectService &) = delete;
    Endpoint endpoint() const;
    void run(std::shared_ptr<arc::ipc::WorkerChannel>);
    void set_broker(std::shared_ptr<BrokerState>, BrokerStart = BrokerStart::Changed);
    // Called by the host UI bridge. The service thread validates the prompt.
    // Capture on the service thread. A response may outlive this generation.
    std::function<void(pb::ConsoleSignInResult)> console_reply(ConnectionId);
    void answer(ApprovalId, std::variant<Allow, Deny>);
    // Bind the agent event reader and command writer to the same launch.
    ConsoleEvents attach_console(std::shared_ptr<AgentCommands>, std::optional<pb::AgentReady> = {});
    void user_event(std::shared_ptr<UserCommands>, ipc::UserPacket);
    void stream_event(std::shared_ptr<AgentCommands>, pb::AgentEvent);
    void stop();
};
} // namespace arc::host
