// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "direct_transport.hpp"

namespace arc::direct {
void host_link(const desktoparc::worker::v1::BrokerOpen &, const Transport::BrokerChannel &, std::stop_token);
} // namespace arc::direct
