// SPDX-License-Identifier: MPL-2.0
#pragma once
#include <condition_variable>
#include <exception>
#include <functional>
#include <mutex>
#include <thread>

namespace arc::encode {
// Runs the slow part of an encoder on a thread of its own, one picture at a
// time.
class EncodeThread {
    const std::function<void()> finished;
    std::mutex mutex;
    std::condition_variable changed;
    std::function<void()> work;
    bool stopping = false;
    std::exception_ptr failure;
    std::thread thread;

    void run() {
        std::unique_lock lock(mutex);
        while (true) {
            changed.wait(lock, [this] { return work || stopping; });
            if (stopping)
                return;
            lock.unlock();
            std::exception_ptr error;
            try {
                work();
            } catch (...) {
                error = std::current_exception();
            }
            lock.lock();
            work = {};
            failure = error;
            lock.unlock();
            finished();
            lock.lock();
        }
    }

  public:
    // Calls FINISHED on the thread after each picture.
    explicit EncodeThread(std::function<void()> finished)
        : finished(std::move(finished)), thread([this] { run(); }) {}
    // Waits for the picture at work.
    ~EncodeThread() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        changed.notify_one();
        thread.join();
    }
    EncodeThread(const EncodeThread &) = delete;
    EncodeThread &operator=(const EncodeThread &) = delete;
    // Whether there is room for a picture. Throws if the last one failed.
    bool ready() {
        std::lock_guard lock(mutex);
        if (failure)
            std::rethrow_exception(failure);
        return !work;
    }
    // Call only when it is ready.
    void start(std::function<void()> next) {
        {
            std::lock_guard lock(mutex);
            work = std::move(next);
        }
        changed.notify_one();
    }
};
} // namespace arc::encode
