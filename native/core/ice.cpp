// SPDX-License-Identifier: MPL-2.0
#include "ice.hpp"
#include "session.hpp"
#include <algorithm>
#include <stdexcept>

namespace arc::ice {
rtc::Configuration Options::configuration() const {
    if (ports.first > ports.last || (!ports.first && ports.last))
        throw std::invalid_argument("invalid ICE port range");
    rtc::Configuration config;
    config.disableAutoNegotiation = true;
    config.forceMediaTransport = true;
    config.maxMessageSize = max_channel_message;
    config.portRangeBegin = ports.first;
    config.portRangeEnd = ports.last;
    config.bindAddress = bind;
    if (policy == Policy::RelayOnly)
        config.hostAddresses.emplace();
    else if (!bind)
        config.hostAddresses = host_addresses();
    for (const auto &server : servers) {
        const bool turn = server.type == rtc::IceServer::Type::Turn;
        if ((turn && policy == Policy::DirectOnly) || (!turn && policy == Policy::RelayOnly))
            continue;
        config.iceServers.push_back(server);
    }
    if (policy == Policy::RelayOnly) {
        if (config.iceServers.empty())
            throw std::invalid_argument("relay-only ICE needs a TURN server");
        config.iceTransportPolicy = rtc::TransportPolicy::Relay;
    }
    return config;
}

void LocalCandidates::start_mapping(const rtc::PeerConnection &connection,
                                    const std::vector<rtc::Candidate> &candidates) {
    if (!gateway || connection.config()->iceTransportPolicy == rtc::TransportPolicy::Relay)
        return;
    std::vector<Endpoint> sockets;
    for (const auto &candidate : candidates) {
        if (candidate.type() == rtc::Candidate::Type::Host &&
            candidate.transportType() == rtc::Candidate::TransportType::Udp &&
            candidate.family() == rtc::Candidate::Family::Ipv4)
            sockets.emplace_back(ip::make_address_v4(candidate.address().value()), candidate.port().value());
    }
    if (sockets.empty()) {
        status = "no local IPv4 ICE socket to map";
        return;
    }
    mapping = std::make_unique<MappingWorker>(std::move(gateway), std::move(sockets), std::move(notify));
}
const std::optional<MappingWorker::Result> &LocalCandidates::mapping_status() {
    if (mapping)
        if (auto latest = mapping->poll())
            status = std::move(*latest);
    return status;
}
bool LocalCandidates::mapping_changed() {
    if (!announced)
        return false;
    auto current = std::get_if<Lease>(&mapping_status().value());
    return !current || current->external != *announced;
}

bool LocalCandidates::poll(const rtc::PeerConnection &connection, const Publish &publish) {
    if (ended)
        return true;
    auto description = connection.localDescription().value();
    auto candidates = description.candidates();
    if (published > candidates.size())
        throw std::logic_error("ICE generation replaced during gathering");
    while (published < candidates.size()) {
        publish(candidates[published].candidate());
        ++published;
    }
    if (!description.ended())
        return false;
    if (!mapping && !status)
        start_mapping(connection, candidates);
    if (mapping && !mapping_status())
        return false;
    if (status) {
        if (auto lease = std::get_if<Lease>(&*status)) {
            const auto &external = lease->external;
            // A STUN binding on the same socket may already advertise this endpoint.
            auto same = [&](const rtc::Candidate &other) {
                return other.type() == rtc::Candidate::Type::ServerReflexive &&
                       other.transportType() == rtc::Candidate::TransportType::Udp &&
                       other.address() == external.address().to_string() && other.port() == external.port();
            };
            if (std::ranges::none_of(candidates, same))
                publish(lease->candidate());
            announced = external;
        }
    }
    publish(std::nullopt);
    ended = true;
    return true;
}

void RemoteCandidates::install(rtc::Description description) {
    connection.setRemoteDescription(std::move(description));
    installed = true;
    for (auto &candidate : early)
        connection.addRemoteCandidate(std::move(candidate));
    early.clear();
}

void RemoteCandidates::receive(std::optional<std::string_view> line) {
    if (!line) {
        ended = true;
        return;
    }
    if (ended || line->size() > 4096 || count >= 256)
        throw std::invalid_argument("invalid ICE candidate batch");
    rtc::Candidate candidate{std::string(*line)};
    ++count;
    if (installed)
        connection.addRemoteCandidate(std::move(candidate));
    else
        early.push_back(std::move(candidate));
}
} // namespace arc::ice
