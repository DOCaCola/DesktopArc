// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "clipboard.hpp"
#include <atomic>
#include <condition_variable>
#include <functional>
#include <thread>
#include <windows.h>

namespace arc::agent {
// The window thread owns the Windows clipboard and Sync. A pending
// WM_RENDERFORMAT must be able to receive chunks even while it waits.
class ClipboardWindow {
    using Command = desktoparc::v1::AgentCommand;
    using Publish = std::function<void(desktoparc::v1::AgentEvent)>;
    struct Window;
    Publish publish;
    std::mutex mutex;
    std::deque<Command> pending;
    std::condition_variable changed;
    size_t bytes = 0;
    std::atomic<bool> closed = false;
    HANDLE wake;
    std::jthread thread;
    void run();
    std::optional<Command> next(DWORD timeout);
  public:
    explicit ClipboardWindow(Publish);
    ~ClipboardWindow();
    void post(const Command &);
};
} // namespace arc::agent
