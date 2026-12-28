// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "display.hpp"

namespace arc::display {
inline constexpr uint32_t max_virtual_width = 7680, max_virtual_height = 4320;
struct VirtualLayout {
    std::vector<VirtualDisplaySpec> displays, anticipated;
    static VirtualLayout plan(const desktoparc::v1::DisplayRequest &, std::span<const ClientScreen>);
};

// The driver exposes the same list of modes on every output. A topology
// may use fewer outputs than are available on an already running device.
struct VirtualCatalog {
    unsigned outputs;
    std::vector<Mode> modes;
    static VirtualCatalog build(const VirtualLayout &, std::span<const ClientScreen>);
    bool serves(const VirtualLayout &) const;
    std::optional<VirtualDisplaySpec> fit(const VirtualLayout &, const desktoparc::v1::DisplayStatus &) const;
    std::string settings_xml() const;
};
} // namespace arc::display
