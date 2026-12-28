// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <stop_token>

namespace arc::host {
class RestartDelay {
    std::chrono::seconds next{1};

  public:
    std::chrono::seconds failed(std::chrono::steady_clock::duration uptime) {
        using namespace std::chrono_literals;
        if (uptime >= 60s)
            next = 1s;
        auto delay = next;
        next = std::min(next * 2, 30s);
        return delay;
    }
};

// A generation owns all session-bound processes, pipes and client grants.
// A console change cancels only that generation. Service stop is permanent.
class Supervisor {
    std::mutex mutex;
    std::condition_variable changed;
    std::stop_source generation;
    uint32_t session = UINT32_MAX;
    bool stopped = false, moved = false;

  public:
    void stop() {
        std::unique_lock lock(mutex);
        stopped = true;
        auto current = generation;
        lock.unlock();
        current.request_stop();
        changed.notify_one();
    }
    void console_changed(uint32_t active) {
        std::unique_lock lock(mutex);
        if (session == active)
            return;
        moved = true;
        auto current = generation;
        lock.unlock();
        current.request_stop();
        changed.notify_one();
    }
    template <class Active, class Launch, class Report>
    void run(Active active, Launch launch, Report report) {
        using namespace std::chrono_literals;
        using Clock = std::chrono::steady_clock;
        RestartDelay retry;
        std::unique_lock lock(mutex);
        while (!stopped) {
            if (moved)
                retry = {};
            moved = false;
            generation = std::stop_source();
            auto token = generation.get_token();
            session = active();
            if (session == UINT32_MAX) {
                changed.wait_for(lock, 1s, [&] { return stopped || moved; });
                continue;
            }
            lock.unlock();
            auto start = Clock::now();
            try {
                launch(session, token);
            } catch (const std::exception &error) {
                if (!token.stop_requested())
                    report(error);
            }
            lock.lock();
            if (!stopped && !moved)
                changed.wait_for(lock, retry.failed(Clock::now() - start),
                                 [&] { return stopped || moved; });
        }
    }
};
} // namespace arc::host
