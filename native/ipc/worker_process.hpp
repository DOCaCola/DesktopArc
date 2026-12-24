// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "worker_channel.hpp"
#include <windows.h>
#include <filesystem>

namespace arc::ipc {
// The service supplies the installed absolute executable path and the
// primary service-logon token matching its provisioned account SID.
class WorkerProcess final : public WorkerChannel {
    struct State;
    std::unique_ptr<State> state;
    void read(std::span<char>, Deadline) override;
    void write(std::span<const char>, Deadline) override;

  public:
    WorkerProcess(const std::filesystem::path &program, HANDLE service_logon, PSID expected_account);
    ~WorkerProcess() override;
    HANDLE process() const;
    void interrupt() noexcept override;
};

// Call only at transport process entry, before starting worker threads.
std::unique_ptr<WorkerChannel> inherited_worker_channel(int argc, char **argv);
} // namespace arc::ipc
