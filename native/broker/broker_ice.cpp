// SPDX-License-Identifier: MPL-2.0
#include "broker_ice.hpp"
#include "turn.hpp"

namespace arc::broker {
ice::Options ice_options(const Settings &settings, ice::Ports ports, std::optional<std::string> bind) {
    auto policy = settings.mode == Mode::Direct  ? ice::Policy::DirectOnly
                  : settings.mode == Mode::Relay ? ice::Policy::RelayOnly
                                                 : ice::Policy::Automatic;
    ice::Options result{policy, ports, std::move(bind), {}};
    if (settings.port_mapping && policy != ice::Policy::RelayOnly)
        result.mapping_gateway = ice::default_network;
    for (auto &server : settings.servers) {
        auto address = IceAddress::parse(server.url);
        if (!address.relay) {
            if (settings.mode != Mode::Relay)
                result.servers.emplace_back(address.host, address.port);
            continue;
        }
        if (settings.mode == Mode::Direct)
            continue;
        RelayEndpoint endpoint{address.host,   address.port, server.user, server.password,
                               *address.relay, {},           {}};
        if (settings.proxy && endpoint.transport != rtc::IceServer::RelayType::TurnUdp)
            endpoint.proxy = http_proxy(*settings.proxy);
        result.servers.push_back(endpoint.configure(std::make_shared<StreamStats>()));
    }
    return result;
}
} // namespace arc::broker
