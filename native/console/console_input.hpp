// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "injector.hpp"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace arc::console {
// Runs on the input thread.
using OpenInput = std::function<std::unique_ptr<InputDesktop>()>;
#ifdef _WIN32
std::unique_ptr<InputDesktop> open_input();
#endif

// The input of the clients goes in on a thread of its own. Keys wait for each
// other there.
class ConsoleInput {
    using Task = std::function<void(Injector &)>;
    std::function<uint64_t()> now_micros;
    std::function<void(std::exception_ptr)> report;
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Task> tasks;
    bool stopped = false;
    std::atomic<uint64_t> pointer_time = 0, key_time = 0;
    std::atomic<uint32_t> pointer_sequence = 0;
    std::thread thread;
    void post(Task task);
    void run(const OpenInput &open);
    void attempt(Injector &, const Task &);
    void apply(Injector &, const InputBatch &);

  public:
    ConsoleInput(OpenInput open, std::function<uint64_t()> now_micros,
                 std::function<void(std::exception_ptr)> report);
    // Drops what waits and releases held input.
    ~ConsoleInput();
    bool dispatch(const desktoparc::v1::AgentCommand &);
    void set_displays(std::map<uint8_t, Area> areas);
    // When input last went in, in microseconds
    uint64_t last_pointer_input() const { return pointer_time; }
    uint64_t last_key_input() const { return key_time; }
    // Cursor updates carry it back to the client.
    uint32_t last_pointer_sequence() const { return pointer_sequence; }
};
} // namespace arc::console
