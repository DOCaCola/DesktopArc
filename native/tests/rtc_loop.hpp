// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "direct_transport.hpp"
#include "identity.hpp"
#include <condition_variable>
#include <deque>
#include <future>
#include <iostream>
#include <map>
#include <mutex>

namespace arc::test {
// Isolate the IPC byte stream, keeping both real framing implementations
// and the full network path. No service account or installed worker needed.
class LocalLink final : public ipc::WorkerChannel {
  public:
    struct Queue {
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<std::string> frames;
        size_t offset = 0;
        bool closed = false;
        void close() {
            std::lock_guard lock(mutex);
            closed = true;
            changed.notify_all();
        }
    };
    struct Closed : std::exception {};
    LocalLink(Side side, Queue &rx, Queue &tx) : WorkerChannel(side), in(rx), out(tx) {}
    void interrupt() noexcept override {
        in.close();
        out.close();
    }
  private:
    Queue &in, &out;
    void read(std::span<char> bytes, ipc::Deadline until) override {
        std::unique_lock lock(in.mutex);
        auto available = [&] { return in.closed || !in.frames.empty(); };
        if (until == ipc::Deadline::max())
            in.changed.wait(lock, available);
        else if (!in.changed.wait_until(lock, until, available))
            throw std::runtime_error("loopback read deadline");
        if (in.closed)
            throw Closed{};
        auto &frame = in.frames.front();
        if (bytes.size() > frame.size() - in.offset)
            throw std::runtime_error("worker read across frame boundary");
        frame.copy(bytes.data(), bytes.size(), in.offset);
        in.offset += bytes.size();
        if (in.offset == frame.size()) {
            in.frames.pop_front();
            in.offset = 0;
        }
    }
    void write(std::span<const char> bytes, ipc::Deadline) override {
        std::lock_guard lock(out.mutex);
        if (out.closed)
            throw Closed{};
        out.frames.emplace_back(bytes.data(), bytes.size());
        out.changed.notify_one();
    }
};
class LoopTransport {
    LocalLink::Queue into_host, into_worker;
    LocalLink worker{LocalLink::Side::Transport, into_worker, into_host};
    std::future<void> task;
  public:
    std::shared_ptr<LocalLink> service =
        std::make_shared<LocalLink>(LocalLink::Side::Service, into_host, into_worker);
    explicit LoopTransport(arc::direct::Transport::Session session, arc::direct::Transport::Broker dial = {}) {
        task = std::async(std::launch::async, [this, session = std::move(session), dial = std::move(dial)] {
            try {
                arc::direct::Transport::run(worker, session, [](std::exception_ptr failure) {
                    try {
                        std::rethrow_exception(failure);
                    } catch (const std::exception &error) {
                        std::cerr << error.what() << std::endl;
                    }
                }, dial);
            } catch (const LocalLink::Closed &) {
            }
        });
    }
    void join() { task.get(); }
    ~LoopTransport() {
        worker.interrupt();
        if (task.valid())
            task.wait();
    }
};
} // namespace arc::test

#ifdef _WIN32
// Test executables only. Resolve each synthetic client path to an ephemeral
// identity for this process. No Windows user or host key store is opened.
namespace arc::identity {
Device Device::load_or_create(const std::filesystem::path &path) {
    static std::mutex mutex;
    static std::map<std::filesystem::path, Device> fixtures;
    std::lock_guard lock(mutex);
    if (auto key = fixtures.find(path); key != fixtures.end())
        return key->second;
    return fixtures.emplace(path, Device::generate()).first->second;
}
} // namespace arc::identity
#endif
