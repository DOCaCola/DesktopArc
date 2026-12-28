// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "win_pipe.hpp"
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace arc::ipc {
// One budget for the whole host, including enrollment and worker restarts.
class WorkerLogBudget {
    std::mutex mutex;
    static constexpr int burst = 8;
    int credits = burst;
    win::Deadline refill{};
    uint64_t dropped = 0;

  public:
    bool take(win::Deadline now, uint64_t &suppressed);
};

class WorkerErrors {
    WorkerLogBudget &budget;
    std::string line;
    bool truncated = false;

  public:
    static constexpr size_t limit = 1024;
    explicit WorkerErrors(WorkerLogBudget &budget) : budget(budget) {}
    void append(std::string_view bytes, win::Deadline now);
    void flush(win::Deadline now);
};

// The CRT writes synchronously. Only the service end uses overlapped I/O.
class WorkerErrorPipe {
    win::Pipe input;
    win::Handle output;
    win::Handle stop;
    std::jthread reader;

  public:
    WorkerErrorPipe(const std::wstring &name, SECURITY_ATTRIBUTES &security);
    HANDLE writer() const { return output.get(); }
    void launched();
};
} // namespace arc::ipc
