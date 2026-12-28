// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "portmap.hpp"
#include <rtc/rtc.hpp>
#include <functional>
#include <string_view>

namespace arc::ice {
enum class Policy { Automatic, DirectOnly, RelayOnly };
struct Ports {
    uint16_t first;
    uint16_t last;
};
inline constexpr Ports host_ports{40401, 40499};
inline constexpr Ports ephemeral{0, 0};

// Snapshot eligible local addresses for a fresh ICE generation.
std::vector<std::string> host_addresses();
struct Options {
    Policy policy;
    Ports ports;
    std::optional<std::string> bind;
    std::vector<rtc::IceServer> servers;
    // Set by a brokered host only. Direct sessions and clients leave this empty.
    MappingWorker::Gateway mapping_gateway = {};
    rtc::Configuration configuration() const;
};

// One instance per ICE generation. Take candidates from the same locked
// description snapshot as the end marker. The signaling thread owns the
// cursor and performs all writes, including the final null candidate.
class LocalCandidates {
    size_t published = 0;
    bool ended = false;
    MappingWorker::Gateway gateway;
    std::function<void()> notify;
    std::unique_ptr<MappingWorker> mapping;
    std::optional<MappingWorker::Result> status;
    std::optional<Endpoint> announced;
    void start_mapping(const rtc::PeerConnection &, const std::vector<rtc::Candidate> &);

  public:
    // A host can opt into mapping with default_network. Clients and
    // relay-only connections never need to contact a gateway.
    LocalCandidates() = default;
    explicit LocalCandidates(MappingWorker::Gateway resolver, std::function<void()> wake = {})
        : gateway(std::move(resolver)), notify(std::move(wake)) {}
    using Publish = std::function<void(std::optional<std::string>)>;
    bool poll(const rtc::PeerConnection &connection, const Publish &publish);
    const std::optional<MappingWorker::Result> &mapping_status();
    // A changed address needs a fresh ICE generation. No candidates can
    // be sent after the end marker for the old generation.
    bool mapping_changed();
};

// Only install descriptions after signature verification. Candidates can
// precede the description on a resumed signaling connection.
class RemoteCandidates {
    rtc::PeerConnection &connection;
    std::vector<rtc::Candidate> early;
    size_t count = 0;
    bool installed = false, ended = false;

  public:
    explicit RemoteCandidates(rtc::PeerConnection &connection) : connection(connection) {}
    void install(rtc::Description description);
    void receive(std::optional<std::string_view> line);
};
} // namespace arc::ice
