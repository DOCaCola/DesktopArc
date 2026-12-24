// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "session.hpp"
#include <atomic>
#include <condition_variable>
#include <exception>
#include <mutex>

namespace arc {
// One consumer. Latch work that arrives between the final drain and sleep.
// RTC callbacks may outlive the session and only hold the wake object.
class SessionWake {
    std::mutex mutex;
    std::condition_variable changed;
    std::exception_ptr failure;
    bool pending = false;
    std::atomic_bool writable = false;

  public:
    void notify() {
        {
            std::lock_guard lock(mutex);
            if (pending)
                return;
            pending = true;
        }
        changed.notify_one();
    }
    // A media writer must distinguish a writable edge from unrelated work.
    void signal_writable() {
        writable.store(true);
        notify();
    }
    bool take_writable() { return writable.exchange(false); }
    void fail(std::exception_ptr error) {
        {
            std::lock_guard lock(mutex);
            failure = std::move(error);
        }
        changed.notify_one();
    }
    bool wait(Clock::time_point deadline) {
        std::unique_lock lock(mutex);
        auto ready = [&] { return pending || failure; };
        if (deadline == Clock::time_point::max())
            changed.wait(lock, ready);
        else
            changed.wait_until(lock, deadline, ready);
        if (failure)
            std::rethrow_exception(failure);
        bool notified = pending;
        pending = false;
        return notified;
    }
};
} // namespace arc
