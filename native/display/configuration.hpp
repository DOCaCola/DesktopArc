// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "topology.hpp"
#include <filesystem>
#include <span>
#include <windows.h>

namespace arc::display {
struct Configuration {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
};

struct DisplaySystem {
    virtual ~DisplaySystem() = default;
    virtual Configuration read(UINT32 flags) = 0;
    virtual void apply(Configuration, UINT32 flags) = 0;
    virtual DWORD boot() = 0;
    virtual bool managed(LUID) = 0;
    virtual bool scale(const DISPLAYCONFIG_PATH_SOURCE_INFO &, uint32_t percent) = 0;
};
class WindowsDisplays final : public DisplaySystem {
    std::wstring fragment;

  public:
    explicit WindowsDisplays(std::wstring_view instance);
    Configuration read(UINT32 flags) override;
    void apply(Configuration, UINT32 flags) override;
    DWORD boot() override;
    bool managed(LUID) override;
    bool scale(const DISPLAYCONFIG_PATH_SOURCE_INFO &, uint32_t percent) override;
};

void save(DisplaySystem &, const std::filesystem::path &);
// The service removes the journal only after the driver also stopped.
void restore(DisplaySystem &, const std::filesystem::path &);
using Specs = google::protobuf::RepeatedPtrField<desktoparc::v1::VirtualDisplaySpec>;
TargetOrder activate(DisplaySystem &, unsigned count);
bool resize(DisplaySystem &, const Specs &, const TargetOrder &);
desktoparc::v1::TopologyApplied applied(const std::vector<desktoparc::v1::HostMonitor> &,
                                       const TargetOrder &actual, const TargetOrder &requested);
} // namespace arc::display
