// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "desktoparc.pb.h"
#include <string_view>
#include <vector>

namespace arc::display {
struct Target {
    int32_t high;
    uint32_t low, id;
    bool operator==(const Target &) const = default;
};
using TargetOrder = std::vector<Target>;
int scale_step(uint32_t percent);
// One entry per active desktop source, in Windows path priority order.
// An empty instance ID means there is no managed virtual adapter.
std::vector<desktoparc::v1::HostMonitor> monitors(std::wstring_view instance_id, TargetOrder *order = nullptr);
} // namespace arc::display
