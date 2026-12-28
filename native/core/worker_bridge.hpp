// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "worker.hpp"
#include "worker_channel.hpp"

namespace arc::host {
struct WorkerConnection {
    uint64_t generation;
    ConnectionId id;
};
// One instance per service. Replacing the child revokes every connection
// before closing the old pipes and gives the new child a fresh generation.
class WorkerBridge {
    const identity::Device &identity;
    Access &store;
    ServiceEvents &events;
    uint64_t generation = 0;
    std::shared_ptr<arc::ipc::WorkerChannel> channel;
    std::unique_ptr<Worker> dispatcher;
    void flush_notices(Time deadline);
    void permit(ConnectionId, Time deadline);
    void check_generation(WorkerConnection) const;

  public:
    WorkerBridge(const identity::Device &, Access &, ServiceEvents &);
    ~WorkerBridge();
    void start(std::shared_ptr<arc::ipc::WorkerChannel>);
    void on_motors(std::function<void()> wake) { dispatcher->on_motors(std::move(wake)); }
    WorkerConnection current(ConnectionId id) const { return {generation, id}; }
    void console_result(WorkerConnection, const pb::ConsoleSignInResult &, Time deadline);
    void on_media(std::function<void(WorkerConnection, uint64_t)>);
    void media_ready(WorkerConnection, uint64_t request, Time deadline);
    void attach_console(std::shared_ptr<AgentCommands>, Time deadline, const pb::AgentReady *ready = nullptr);
    void user_event(std::shared_ptr<UserCommands>, ipc::UserPacket, Context, Time deadline);
    void stream_event(AgentCommands &, const pb::AgentEvent &, Time deadline);
    void audio_endpoints(AgentCommands &, std::optional<AudioReport>, Time deadline);
    Time feedback(Time now, Time deadline);
    void shutdown_clients(Time deadline) {
        dispatcher->shutdown_clients();
        flush_notices(deadline);
    }
    bool departing() const { return dispatcher->departing(); }
    bool shutdown_displays() { return events.shutdown_displays(); }
    void stop() noexcept;
    bool running() const { return bool(dispatcher); }
    WorkerConnection open(identity::PublicKey, const pb::Hello &, std::optional<std::string> address,
                          Time deadline);
    void set_broker(std::shared_ptr<BrokerState>, std::string host_name, BrokerStart, Time deadline);
    WorkerConnection attach(std::shared_ptr<DirectEndpoint>, pb::Hello, std::string address, Time deadline);
    void complete(WorkerConnection, ipc::Reply, Time deadline);
    void disconnected(WorkerConnection, Time deadline);
    void handle(std::string_view command, Context, Time deadline);
    bool answer(ApprovalId, std::variant<Allow, Deny>, Context, Time deadline);
    Time deadline() const { return dispatcher->deadline(); }
    void expire(Context, Time deadline);
    void renegotiate(WorkerConnection, Time deadline);
    void select_displays(WorkerConnection, std::span<const uint8_t>);
    // Read one complete request, obtain current policy/time, and send the
    // decision under a single deadline. Transport failure ends this generation.
    void dispatch(Time deadline, const std::function<Context()> &context);
};
} // namespace arc::host
