// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "worker.pb.h"
#include <cstdint>
#include <stdexcept>

namespace arc::host {
// Only the transport settings go to the network process. It never needs
// access to the service data directory or to the rest of host.toml.
struct WorkerSettings {
    uint16_t first, last;

    desktoparc::worker::v1::NetworkSettings encode() const {
        desktoparc::worker::v1::NetworkSettings message;
        message.set_ice_port_first(first);
        message.set_ice_port_last(last);
        return message;
    }
    static WorkerSettings decode(const desktoparc::worker::v1::NetworkSettings &message) {
        const auto first = message.ice_port_first(), last = message.ice_port_last();
        if (first > last || last > UINT16_MAX || (!first && last))
            throw std::invalid_argument("invalid network worker ICE port range");
        return {uint16_t(first), uint16_t(last)};
    }
};
} // namespace arc::host
