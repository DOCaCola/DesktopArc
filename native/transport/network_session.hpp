// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "direct_transport.hpp"
#include "ice.hpp"
namespace arc::direct {
void session(TransportSocket &, const ice::Options &);
}
