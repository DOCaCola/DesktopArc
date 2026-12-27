// SPDX-License-Identifier: MPL-2.0
#include "encode_thread.hpp"
#include <atomic>
#include <chrono>
#include <iostream>
#include <semaphore>
#include <stdexcept>

using arc::encode::EncodeThread;
using namespace std::chrono_literals;
static void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}

int main() try {
    std::counting_semaphore<8> finished(0);
    {
        EncodeThread thread([&] { finished.release(); });
        require(thread.ready(), "room for a first picture");
        for (int n = 0; n < 100; ++n) {
            std::binary_semaphore started(0), proceed(0);
            thread.start([&] {
                started.release();
                proceed.acquire();
            });
            require(started.try_acquire_for(5s), "work on the thread");
            require(!thread.ready(), "one picture at a time");
            proceed.release();
            require(finished.try_acquire_for(5s), "news about the end");
            require(thread.ready(), "room for the next picture");
        }
        thread.start([] { throw std::runtime_error("no encoder"); });
        require(finished.try_acquire_for(5s), "news about a failure");
        bool failed = false;
        try {
            thread.ready();
        } catch (const std::runtime_error &) {
            failed = true;
        }
        require(failed, "the failure of the last picture");
    }
    std::atomic<bool> done = false;
    {
        std::binary_semaphore started(0);
        EncodeThread thread([] {});
        thread.start([&] {
            started.release();
            std::this_thread::sleep_for(50ms);
            done = true;
        });
        started.acquire();
    }
    require(done, "the picture at work before the end");
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
