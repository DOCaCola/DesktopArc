// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "agent.hpp"
#include "log.hpp"
#include "session.hpp"
#include "win_pipe.hpp"
#include <deque>

namespace arc::agent {
// The media threads must never wait for the service to read the event pipe.
// Losing a state change would desynchronize the service and the console, so
// a full queue ends this launch and wakes a pending command read.
class Events {
    ipc::AgentLink &link;
    ipc::win::Handle failed = ipc::win::own(CreateEventW(nullptr, TRUE, FALSE, nullptr), "agent failure event");
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<desktoparc::v1::AgentEvent> pending;
    size_t bytes = 0;
    bool closed = false;
    std::thread writer;

    void run() try {
        std::unique_lock lock(mutex);
        for (;;) {
            changed.wait(lock, [&] { return closed || !pending.empty(); });
            if (pending.empty())
                return;
            auto event = std::move(pending.front());
            pending.pop_front();
            bytes -= event.ByteSizeLong();
            lock.unlock();
            link.send(frame(event), std::chrono::steady_clock::now() + std::chrono::seconds(5));
            lock.lock();
        }
    } catch (const std::exception &error) {
        log::write(log::Level::Error, arc::diagnostic(error));
        abort();
    }

  public:
    explicit Events(ipc::AgentLink &link) : link(link), writer([this] { run(); }) {}
    ~Events() {
        {
            std::lock_guard lock(mutex);
            closed = true;
        }
        changed.notify_one();
        writer.join();
    }
    void abort() {
        {
            std::lock_guard lock(mutex);
            closed = true;
            pending.clear();
        }
        SetEvent(failed.get());
        changed.notify_one();
    }
    void publish(desktoparc::v1::AgentEvent event) {
        std::unique_lock lock(mutex);
        if (closed)
            return;
        const auto size = event.ByteSizeLong();
        if (pending.size() >= 512 || size > max_frame - bytes) {
            lock.unlock();
            log::write(log::Level::Error, "agent event queue overrun");
            abort();
            return;
        }
        bytes += size;
        pending.push_back(std::move(event));
        changed.notify_one();
    }
    desktoparc::v1::AgentCommand receive() {
        if (WaitForSingleObject(failed.get(), 0) == WAIT_OBJECT_0)
            throw std::runtime_error("agent event delivery failed");
        return unframe<desktoparc::v1::AgentCommand>(link.receive(ipc::Deadline::max(), failed.get()));
    }
};
} // namespace arc::agent
