// SPDX-License-Identifier: MPL-2.0
#include "worker.hpp"
#include "endpoints.hpp"
#include "agent_fixture.hpp"
#include "worker_channel.hpp"
#include <iostream>

namespace {
using namespace agent_test;
using desktoparc::v1::AgentCommand;
using arc::host::AgentCommandQueue;
using namespace std::chrono_literals;

AgentCommand start(std::string endpoint) {
    AgentCommand message;
    message.mutable_start_microphone()->set_endpoint_id(std::move(endpoint));
    return message;
}
AgentCommand sample() {
    AgentCommand message;
    std::string bytes(arc::ipc::microphone_packet_limit, 'x');
    bytes[1] = '\0';
    message.set_microphone_packet(std::move(bytes));
    return message;
}

void console(const AgentNames &names, DWORD pid, std::string_view mode) {
    auto link = AgentLink::connect(names, pid);
    if (mode == "exchange") {
        arc::console::EndpointMonitor monitor("first", [] {
            return arc::console::AudioDevices{{{"first", "Cable", "Test"}}, {}, {}};
        }, [&](auto event) { link.send(arc::frame(event), deadline()); },
        [](std::exception_ptr) { require(false); });
        monitor.refresh();
        monitor.refresh();
    }
    require(link.receive(deadline()) == arc::frame(start("first")));
    if (mode == "exit")
        return;
    require(mode == "exchange");
    auto stop = arc::unframe<AgentCommand>(link.receive(deadline()));
    require(stop.stop_microphone());
    require(link.receive(deadline()) == arc::frame(start("second")));
    require(link.receive(deadline()) == arc::frame(sample()));
}

void exchange() {
    AgentListener service;
    Child child(service.names(), L"exchange");
    auto link = std::move(service).accept(child.process.hProcess, deadline());
    unsigned reports = 0;
    bool ended = false;
    {
        arc::host::ConsoleEvents events([&](auto report) {
            if (report)
                ++reports;
            else
                ended = true;
        });
        auto event = arc::unframe<desktoparc::v1::AgentEvent>(link.receive(deadline()));
        require(event.audio_endpoints().microphone_cable().render_id() == "first");
        require(events.dispatch(event) && reports == 1 && !ended);
        AgentCommandQueue queue;
        AgentCommand stop;
        stop.set_stop_microphone(true);
        // Mute removes only samples still waiting for the writer.
        require(queue.enqueue(start("first")) && queue.enqueue(sample()) && queue.enqueue(std::move(stop)));
        require(queue.enqueue(start("second")) && queue.enqueue(sample()));
        queue.close();
        queue.forward(link, 5s);
        child.join();
    }
    require(ended);
}

void departed() {
    AgentListener service;
    Child child(service.names(), L"exit");
    auto link = std::move(service).accept(child.process.hProcess, deadline());
    link.send(arc::frame(start("first")), deadline());
    child.join();
    AgentCommandQueue queue;
    require(queue.enqueue(sample()));
    try {
        queue.forward(link, 5s);
    } catch (const std::system_error &error) {
        auto code = error.code().value();
        require(code == ERROR_BROKEN_PIPE || code == ERROR_NO_DATA || code == ERROR_PIPE_NOT_CONNECTED);
        require(!queue.enqueue(start("second")));
        return;
    }
    throw std::runtime_error("command sent to an exited console");
}
} // namespace

int main(int argc, char **argv) try {
    if (!agent_test::system_user()) {
        std::cerr << "The console command fixture requires LocalSystem\n";
        return 77;
    }
    if (argc == 4) {
        std::string suffix(argv[1]);
        console({std::wstring(suffix.begin(), suffix.end())}, std::stoul(argv[2]), argv[3]);
    } else {
        agent_test::require(argc == 1);
        exchange();
        departed();
    }
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
}
