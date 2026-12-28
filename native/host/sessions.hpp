// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "worker.hpp"
#include <mutex>
#include <set>

namespace arc::host {
// Service callbacks run on the direct service owner thread. The inventory
// changes on the agent reader, so each request takes one consistent snapshot.
class Sessions final : public ServiceEvents {
    struct Viewer {
        pb::Hello hello;
        pb::StreamSettings settings;
        pb::DisplayRequest request;
        pb::StreamedDisplay track;
        bool interrupted = false;
        bool offered = false;
        bool failed = false;
        bool paused = false;
        bool network_paused = false;
        uint32_t rate = 4500;
        uint32_t round_trip_us = 0;
        float loss_fraction = 0;
        std::optional<Time> statistics_at;
    };
    std::map<ConnectionId, Viewer> viewers;
    std::optional<ConnectionId> streaming;
    uint64_t next_stream = 1;
    std::shared_ptr<AgentCommands> commands;
    std::set<uint16_t> held_keys, held_buttons;
    uint32_t previous_session = 0;
    std::mutex inventory_lock;
    pb::AgentReady inventory;
    bool send(pb::AgentCommand command);
    ServiceResponse offer();
    void release_held();
    ServiceResponse start(ConnectionId id, const pb::DisplayRequest &request);
    void feedback(Viewer &, const ipc::VideoFeedback &);
    void pause(const Viewer &);

  public:
    AgentMedia media;
    void console_changed(std::shared_ptr<AgentCommands>, const pb::AgentReady &) override;
    ServiceResponse resume(ConnectionId) override;
    void event(const pb::AgentEvent &);
    ServiceResponse dispatch(ConnectionId, pb::ControlMessage) override;
    void action(ConnectionId, Action) override;
    void input(ConnectionId, std::span<const Input>) override;
    void stream_started(ConnectionId, const pb::StreamStarted &) override;
    void stream_failed(ConnectionId, const pb::AgentError &) override;
    std::optional<pb::HostStatistics> statistics(ConnectionId, const pb::EncoderStatistics &, Time) override;
    void release(ConnectionId) noexcept override;
};
} // namespace arc::host
