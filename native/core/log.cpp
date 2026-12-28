// SPDX-License-Identifier: MPL-2.0
#include "log.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <utility>

namespace arc::log {
namespace {
// Far more than the process writes at once. A slow disk must not fill the
// memory.
constexpr size_t most_lines = 10'000;
std::atomic<Writer *> current = nullptr;

// In UTC, such as 2026-12-25T18:30:00.123456Z
std::string timestamp() {
    using namespace std::chrono;
    const auto now = floor<microseconds>(system_clock::now());
    const auto midnight = floor<days>(now);
    const year_month_day date(midnight);
    const hh_mm_ss time(now - midnight);
    std::array<char, 40> text;
    const int size = std::snprintf(text.data(), text.size(), "%04d-%02u-%02uT%02d:%02d:%02d.%06dZ", int(date.year()),
                                   unsigned(date.month()), unsigned(date.day()), int(time.hours().count()),
                                   int(time.minutes().count()), int(time.seconds().count()),
                                   int(time.subseconds().count()));
    return {text.data(), size_t(size)};
}
void finish_line(std::string &text) {
    for (auto &character : text)
        if (character == '\n' || character == '\r')
            character = ' ';
    text += '\n';
}
std::string_view label(Level level) {
    constexpr std::string_view labels[]{"  OFF", "ERROR", " WARN", " INFO", "DEBUG", "TRACE"};
    return labels[static_cast<size_t>(level)];
}
Level configured() {
    auto value = std::getenv("DESKTOPARC_LOG");
    return threshold(value ? value : "");
}
} // namespace

Level threshold(std::string_view value) {
    std::string text(value);
    for (auto &c : text)
        if ('A' <= c && c <= 'Z')
            c = char(c - 'A' + 'a');
    if (text == "off") return Level::Off;
    if (text == "error") return Level::Error;
    if (text == "warn" || text == "warning") return Level::Warning;
    if (text == "debug") return Level::Debug;
    if (text == "trace") return Level::Trace;
    return Level::Info;
}

Writer::Writer(std::filesystem::path folder, std::string prefix, std::ostream *terminal)
    : directory(std::move(folder)), name(std::move(prefix)), limit(configured()), terminal(terminal) {
    thread = std::thread([this] { run(); });
    current = this;
#ifdef _WIN32
    std::set_terminate(terminate);
#endif
}
Writer::~Writer() {
    {
        std::lock_guard lock(mutex);
        stopped = true;
    }
    changed.notify_one();
    thread.join();
#ifdef _WIN32
    std::set_terminate(previous);
#endif
    current = nullptr;
}
#ifdef _WIN32
// An exception can escape any thread, including the writer itself. Append
// synchronously without taking the queue lock or waiting for the writer.
void Writer::terminate() noexcept {
    const auto &writer = *current.load();
    if (writer.limit >= Level::Error) {
        try {
            auto now = timestamp();
            auto path = writer.directory / (writer.name + "." + now.substr(0, 10));
            auto line = now + " ERROR thread " + std::to_string(GetCurrentThreadId());
            if (auto failure = std::current_exception()) {
                line += " terminated with an uncaught exception";
                try {
                    std::rethrow_exception(failure);
                } catch (const std::exception &error) {
                    line += ". " + arc::diagnostic(error);
                } catch (...) {
                }
            } else {
                line += " called std::terminate";
            }
            finish_line(line);
            auto file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file != INVALID_HANDLE_VALUE) {
                DWORD written;
                WriteFile(file, line.data(), DWORD(line.size()), &written, nullptr);
                CloseHandle(file);
            }
        } catch (...) {
            // Even if diagnostics fail, preserve the process's termination policy.
        }
    }
    writer.previous();
    std::abort();
}
#endif
void Writer::write(Level level, std::string_view message) {
    if (level > limit || level == Level::Off)
        return;
    auto time = timestamp();
    Line line{time.substr(0, 10), std::move(time)};
    line.text.append(" ").append(label(level)).append(" ").append(message);
    finish_line(line.text);
    {
        std::lock_guard lock(mutex);
        if (lines.size() == most_lines) {
            ++lost;
            return;
        }
        lines.push_back(std::move(line));
    }
    changed.notify_one();
}
void Writer::run() {
    std::string day;
    std::ofstream file;
    std::unique_lock lock(mutex);
    for (;;) {
        changed.wait(lock, [&] { return stopped || !lines.empty(); });
        const auto batch = std::exchange(lines, {});
        const auto missing = std::exchange(lost, 0);
        if (batch.empty())
            return;
        lock.unlock();
        for (auto &line : batch) {
            if (line.day != day) {
                day = line.day;
                file = std::ofstream(directory / (name + "." + day), std::ios::app | std::ios::binary);
            }
            file << line.text;
            if (terminal)
                *terminal << line.text;
        }
        if (missing)
            file << timestamp() << label(Level::Warning) << "  " << missing << " lines are missing here\n";
        file.flush();
        if (terminal)
            terminal->flush();
        lock.lock();
    }
}
void write(Level level, std::string_view message) {
    if (auto *writer = current.load())
        writer->write(level, message);
}
} // namespace arc::log
