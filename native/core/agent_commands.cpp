// SPDX-License-Identifier: MPL-2.0
#include "agent_commands.hpp"

namespace arc::host {
bool AgentCommandQueue::enqueue(desktoparc::v1::AgentCommand command) noexcept {
    std::lock_guard lock(mutex);
    if (state != State::Open)
        return false;
    if (command.has_stop_microphone()) {
        // Mute supersedes all samples still waiting for the writer. Preserve
        // ordering of device and input state across an ownership change.
        std::erase_if(pending, [&](const auto &entry) {
            if (!entry.has_microphone_packet())
                return false;
            bytes -= entry.ByteSizeLong();
            return true;
        });
    }
    auto size = command.ByteSizeLong();
    if (command.has_clipboard() && command.clipboard().has_chunk() &&
        (bytes + size > max_frame / 2 || pending.size() >= capacity / 2))
        return false; // Bulk sender retries. Leave room for input and stop commands.
    if (pending.size() == capacity || size > max_frame - bytes) {
        state = State::Overrun;
        ready.notify_one();
        return false;
    }
    bytes += size;
    pending.push_back(std::move(command));
    if (pending.size() == 1)
        ready.notify_one();
    return true;
}

void AgentCommandQueue::close() {
    std::lock_guard lock(mutex);
    if (state == State::Open)
        state = State::Closing;
    ready.notify_one();
}

void AgentCommandQueue::forward(const std::function<void(std::string_view)> &send) {
    std::unique_lock lock(mutex);
    for (;;) {
        ready.wait(lock, [&] { return state != State::Open || !pending.empty(); });
        if (state == State::Overrun) {
            pending.clear();
            throw std::length_error("console command queue overrun");
        }
        if (pending.empty())
            return;
        auto command = std::move(pending.front());
        pending.pop_front();
        bytes -= command.ByteSizeLong();
        lock.unlock();
        try {
            send(frame(command));
        } catch (...) {
            lock.lock();
            state = State::Closing;
            pending.clear();
            throw;
        }
        lock.lock();
    }
}
} // namespace arc::host
