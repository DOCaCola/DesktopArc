// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "ice.hpp"
#include "protocol.hpp"

namespace arc::broker {
ice::Options ice_options(const Settings &, ice::Ports, std::optional<std::string> bind);
} // namespace arc::broker
