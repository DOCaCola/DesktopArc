// SPDX-License-Identifier: MPL-2.0
#include "agent_commands.hpp"
#include "agent.hpp"

namespace arc::host {
void AgentCommandQueue::forward(arc::ipc::AgentLink &link, std::chrono::milliseconds write_timeout) {
    forward([&](std::string_view frame) { link.send(frame, Clock::now() + write_timeout); });
}
} // namespace arc::host
