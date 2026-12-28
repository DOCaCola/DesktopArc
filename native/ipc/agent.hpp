// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "agent_media.hpp"
#include <stop_token>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <windows.h>

namespace arc::ipc {
using Deadline = std::chrono::steady_clock::time_point;
uint64_t now_micros();

struct AgentNames {
    std::wstring suffix;
    std::wstring commands() const;
    std::wstring events() const;
    std::wstring ring() const;
    std::wstring signal() const;
};

// Each direction has one owner thread. A frame includes its four-byte
// little-endian length. A failed transfer closes that direction.
class AgentLink {
    struct State;
    std::unique_ptr<State> state;
    explicit AgentLink(std::unique_ptr<State>);
    friend class AgentListener;

  public:
    ~AgentLink();
    AgentLink(AgentLink &&) noexcept;
    static AgentLink connect(const AgentNames &, DWORD service_pid);
    void send(std::string_view framed, Deadline);
    std::string receive(Deadline, HANDLE cancelled = nullptr);

    // The service consumes all records before waiting on the auto-reset event.
    bool wait_media(Deadline);
    std::optional<Frame> pop();
    // Sole consumer. Run on the ring thread and join before closing the
    // link or agent process handle. An exit detaches only this producer.
    void forward_media(HANDLE agent_process, std::stop_token, host::AgentMedia &);
    // Only the console agent publishes records. Audio and video threads
    // share one serialized producer on the same mapping.
    WriteResult push(const Frame &);
};

// Construct before starting the console agent. The listener and mapping
// are bound to that single launch. A failed accept discards both pipes.
class AgentListener {
    AgentNames names_;
    std::unique_ptr<AgentLink::State> state;

  public:
    AgentListener();
    ~AgentListener();
    const AgentNames &names() const { return names_; }
    AgentLink accept(HANDLE agent_process, Deadline) &&;
};
} // namespace arc::ipc
