// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "desktoparc.pb.h"
#include <string_view>
#include <vector>

namespace arc::display {
// One entry per active desktop source, in Windows path priority order.
// An empty instance ID means there is no managed virtual adapter.
std::vector<desktoparc::v1::HostMonitor> monitors(std::wstring_view instance_id);
} // namespace arc::display
