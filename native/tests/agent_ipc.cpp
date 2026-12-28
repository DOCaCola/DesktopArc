// SPDX-License-Identifier: MPL-2.0
#include "agent_fixture.hpp"
#include "win_pipe.hpp"
#include "framing.hpp"
#include <iostream>
#include <future>
#include <thread>
#include <system_error>

using namespace arc::ipc;
using namespace std::chrono;
using namespace std::chrono_literals;

namespace {
using namespace agent_test;
template <typename F> void expect_error(DWORD expected, F action) {
    try {
        action();
    } catch (const std::system_error &e) {
        if (DWORD(e.code().value()) == expected)
            return;
        throw;
    }
    throw std::runtime_error("expected agent IPC rejection");
}
std::string block(size_t size) {
    std::string result(size + 4, 'x');
    for (unsigned i = 0; i < 4; ++i)
        result[i] = char(size >> (8 * i));
    return result;
}
Frame record(unsigned i) {
    return {Kind::Video, 1, i == 0, 1, i, i + 1, i + 2, std::vector<uint8_t>(600'000 + i, uint8_t(i))};
}
void agent(AgentNames names, DWORD pid, std::string_view mode) {
    if (mode == "exit")
        return;
    if (mode == "unexpected") {
        // Keep the first pipe open while the service checks the peer PID.
        HANDLE pipe = CreateFileW(names.commands().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                  SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        require(pipe != INVALID_HANDLE_VALUE);
        char byte;
        DWORD count;
        auto success = ReadFile(pipe, &byte, 1, &count, nullptr);
        auto error = GetLastError();
        CloseHandle(pipe);
        require(!success && (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED));
        return;
    }
    auto link = AgentLink::connect(names, pid);
    for (auto size : {size_t(0), size_t(17), arc::max_frame}) {
        auto frame = link.receive(deadline());
        require(frame == block(size));
        link.send(frame, deadline());
    }
    for (unsigned i = 0; i < 40; ++i) {
        require(link.push(record(i)) == WriteResult::Written);
        require(link.receive(deadline()) == block(i));
    }
}
void forward() {
    AgentListener service;
    Child child(service.names(), L"exchange");
    auto link = std::move(service).accept(child.process.hProcess, deadline());
    arc::host::AgentMedia media;
    auto feed = media.attach(2, false);
    std::stop_source stop;
    auto loop = std::async(std::launch::async, [&] {
        link.forward_media(child.process.hProcess, stop.get_token(), media);
    });
    try {
        for (auto size : {size_t(0), size_t(17), arc::max_frame}) {
            auto frame = block(size);
            link.send(frame, deadline());
            require(link.receive(deadline()) == frame);
        }
        for (unsigned i = 0; i < 40; ++i) {
            auto ready = std::make_shared<std::promise<void>>();
            auto arrived = ready->get_future();
            auto next = std::get<arc::host::FrameRef>(feed.take([ready] { ready->set_value(); }));
            if (!next) {
                require(arrived.wait_until(deadline()) == std::future_status::ready);
                next = std::get<arc::host::FrameRef>(feed.take({}));
            }
            require(next && *next == record(i));
            link.send(block(i), deadline());
        }
        child.join();
        require(loop.wait_until(deadline()) == std::future_status::ready);
        loop.get();
        bool resumed = false;
        require(!std::get<arc::host::FrameRef>(feed.take([&] { resumed = true; })));
        media.publish(record(0));
        require(resumed && *std::get<arc::host::FrameRef>(feed.take({})) == record(0));
    } catch (...) {
        stop.request_stop();
        throw;
    }
}
void exchange() {
    AgentListener service;
    auto start = now_micros();
    Child child(service.names(), L"exchange");
    auto link = std::move(service).accept(child.process.hProcess, deadline());
    require(!link.wait_media(steady_clock::now()));
    for (auto size : {size_t(0), size_t(17), arc::max_frame}) {
        auto frame = block(size);
        link.send(frame, deadline());
        require(link.receive(deadline()) == frame);
    }
    for (unsigned i = 0; i < 40; ++i) {
        require(link.wait_media(deadline()));
        require(link.pop() == record(i) && !link.pop());
        link.send(block(i), deadline());
    }
    child.join();
    require(now_micros() > start);
}
void concurrent_publishers() {
    AgentListener listener;
    auto agent = AgentLink::connect(listener.names(), GetCurrentProcessId());
    auto service = std::move(listener).accept(GetCurrentProcess(), deadline());
    auto sample = [](unsigned i) {
        return Frame{Kind::Audio, 0, false, 0, i, i + 1, i + 2, std::vector<uint8_t>(300, uint8_t(i))};
    };
    auto audio = std::async(std::launch::async, [&] {
        for (unsigned i = 0; i < 2000; ++i)
            require(agent.push(sample(i)) == WriteResult::Written);
    });
    for (unsigned i = 0; i < 20; ++i)
        require(agent.push(record(i)) == WriteResult::Written);
    audio.get();
    unsigned frames = 0, packets = 0;
    while (auto item = service.pop()) {
        if (item->kind == Kind::Video)
            require(*item == record(frames++));
        else
            require(*item == sample(packets++));
    }
    require(frames == 20 && packets == 2000);
}
void reject() {
    // WaitForMultipleObjects requires a real process handle for the
    // pending accept and media cancellation tests.
    auto process = win::own(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                        GetCurrentProcessId()), "open current process");
    auto self = process.get();
    {
        AgentListener listener;
        expect_error(ERROR_TIMEOUT, [&] { std::move(listener).accept(self, steady_clock::now() + 10ms); });
    }
    {
        AgentListener listener;
        Child child(listener.names(), L"exit");
        expect_error(ERROR_PROCESS_ABORTED,
                     [&] { std::move(listener).accept(child.process.hProcess, deadline()); });
        child.join();
    }
    {
        AgentListener listener;
        expect_error(ERROR_ACCESS_DENIED,
                     [&] { AgentLink::connect(listener.names(), GetCurrentProcessId() + 1); });
    }
    {
        AgentListener listener;
        Child child(listener.names(), L"unexpected");
        expect_error(ERROR_ACCESS_DENIED, [&] { std::move(listener).accept(self, deadline()); });
        child.join();
    }
    {
        AgentListener listener;
        auto agent = AgentLink::connect(listener.names(), GetCurrentProcessId());
        auto service = std::move(listener).accept(self, deadline());
        arc::host::AgentMedia media;
        std::jthread reader([&](std::stop_token stop) { service.forward_media(self, stop, media); });
        reader.request_stop();
        reader.join();
        expect_error(ERROR_TIMEOUT, [&] { service.receive(steady_clock::now() + 10ms); });
        expect_error(ERROR_TIMEOUT, [&] { service.send(block(arc::max_frame), steady_clock::now() + 20ms); });
    }
}
} // namespace
int main(int argc, char **argv) {
    try {
        if (!system_user()) {
            std::cerr << "The agent pipe and global mapping fixture requires LocalSystem\n";
            return 77;
        }
        if (argc == 4) {
            std::string suffix(argv[1]);
            agent({std::wstring(suffix.begin(), suffix.end())}, std::stoul(argv[2]), argv[3]);
        } else {
            require(argc == 1);
            concurrent_publishers();
            reject();
            exchange();
            forward();
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
