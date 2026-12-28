// SPDX-License-Identifier: MPL-2.0
// The log files of the processes on a Windows host. A client can read the last
// lines of them.
#pragma once
#include "diagnostic.hpp"
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace arc::log {
enum class Level { Off, Error, Warning, Info, Debug, Trace };
Level threshold(std::string_view value);

// Writes the lines of the process to a file per day, such as
// arc-agent.log.2026-12-25, on a thread of its own. Create it first in the
// process and destroy it last.
class Writer {
    const std::filesystem::path directory;
    const std::string name;
    const Level limit;
    std::ostream *terminal;
    std::mutex mutex;
    std::condition_variable changed;
    struct Line {
        std::string day, text;
    };
    std::vector<Line> lines;
    size_t lost = 0;
    bool stopped = false;
    std::thread thread;
    void run();
#ifdef _WIN32
    const std::terminate_handler previous = std::get_terminate();
    static void terminate() noexcept;
#endif

  public:
    Writer(std::filesystem::path directory, std::string name, std::ostream *terminal = nullptr);
    // Writes the lines that wait.
    ~Writer();
    Writer(const Writer &) = delete;
    Writer &operator=(const Writer &) = delete;
    void write(Level level, std::string_view message);
};
// Never waits for the disk. Does nothing in a process without a writer.
void write(Level level, std::string_view message);
// For what the process can go on without
template <class Action> void attempt(Action action) {
    try {
        action();
    } catch (const std::exception &error) {
        write(Level::Warning, arc::diagnostic(error));
    }
}
} // namespace arc::log
