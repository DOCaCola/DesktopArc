// SPDX-License-Identifier: MPL-2.0
#include "diagnostic.hpp"
#include "network_session.hpp"
#include "channels.hpp"
#include "worker_process.hpp"
#include "worker_settings.hpp"
#include <iostream>

int main(int argc, char **argv) try {
    arc::configure_sctp();
    auto channel = arc::ipc::inherited_worker_channel(argc, argv);
    const auto setup = arc::unframe<desktoparc::worker::v1::NetworkSettings>(
        channel->receive(arc::Clock::now() + std::chrono::seconds(5)));
    const auto ports = arc::host::WorkerSettings::decode(setup);
    auto session = [ports](arc::direct::TransportSocket &socket) {
        arc::direct::session(socket, {arc::ice::Policy::DirectOnly, {ports.first, ports.last}, {}, {}});
    };
    arc::direct::Transport::run(*channel, session, [](std::exception_ptr failure) {
        try {
            std::rethrow_exception(failure);
        } catch (const std::exception &error) {
            std::cerr << arc::diagnostic(error) << std::endl;
        }
    });
    return 0;
} catch (const std::system_error &error) {
    std::cerr << arc::diagnostic(error) << std::endl;
    return error.code().value();
} catch (const std::exception &error) {
    std::cerr << arc::diagnostic(error) << std::endl;
    return 1;
}
