// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>

#ifdef _WIN32
namespace arc::ipc {
class AgentLink;
}
#endif

namespace arc::host {
// One destination per console agent launch. A failed enqueue permanently
// closes that destination. A stop cannot be dropped on a live agent.
struct AgentCommands {
    virtual ~AgentCommands() = default;
    virtual bool enqueue(desktoparc::v1::AgentCommand) noexcept = 0;
};

// The service thread owns admission. Only the writer touches the pipe.
// Close after releasing the sessions. Join the writer before closing the link.
class AgentCommandQueue final : public AgentCommands {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<desktoparc::v1::AgentCommand> pending;
    size_t bytes = 0;
    enum class State { Open, Closing, Overrun };
    State state = State::Open;

  public:
    static constexpr size_t capacity = 512;
    bool enqueue(desktoparc::v1::AgentCommand) noexcept override;
    void close();
    // A write failure or overrun ends the launch and propagates to the
    // supervisor. Never reconnect this writer to another console.
    void forward(const std::function<void(std::string_view)> &send);
#ifdef _WIN32
    void forward(arc::ipc::AgentLink &link, std::chrono::milliseconds write_timeout);
#endif
};
} // namespace arc::host
