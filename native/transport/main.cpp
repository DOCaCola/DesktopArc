// SPDX-License-Identifier: MPL-2.0
#include "diagnostic.hpp"
#include "enrollment.hpp"
#include "host_link.hpp"
#include "network_session.hpp"
#include "channels.hpp"
#include "worker_process.hpp"
#include "worker_settings.hpp"
#include <iostream>

int main(int argc, char **argv) try {
    auto channel = arc::ipc::inherited_worker_channel(argc, argv);
    const auto setup = arc::unframe<desktoparc::worker::v1::NetworkSettings>(
        channel->receive(arc::Clock::now() + std::chrono::seconds(5)));
    if (setup.has_enrollment()) {
        arc::broker::serve_enrollment(*channel, setup.enrollment());
        return 0;
    }
    arc::configure_sctp();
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
    }, arc::direct::host_link);
    return 0;
} catch (const std::system_error &error) {
    std::cerr << arc::diagnostic(error) << std::endl;
    return error.code().value();
} catch (const std::exception &error) {
    std::cerr << arc::diagnostic(error) << std::endl;
    return 1;
}
